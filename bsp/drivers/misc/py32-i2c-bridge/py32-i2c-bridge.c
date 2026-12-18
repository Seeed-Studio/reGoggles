// SPDX-License-Identifier: GPL-2.0
/*
 * py32-i2c-bridge.c — reGoggles camera-2 I2C forward bridge (PY32F031).
 *
 * A PY32F031 on the camera-2 board owns the sensor's local I2C segment
 * (both SC1220IOTs strap to 0x10, so camera-2 can never sit on TWI1
 * directly). The MCU answers TWI1 at 0x11 with the samd21-bridge-v2.1 FWD
 * mailbox (SPEC in mcu/py32-i2c-proxy): stage target/counts/payload, arm
 * with GO, poll STAT, results park in RBUF. This driver turns that mailbox
 * into a standard i2c_adapter — the sensor binds at its NATIVE address on
 * the new bus and every existing client driver (sc1220iot included) works
 * unmodified.
 *
 * The MCU also carries a bootloader with an upgrade service at the same
 * address (mcu/py32-i2c-proxy/src/py32_proto.h). This driver exposes it as
 * sysfs on the i2c client (fw_state, chip_id, diag, stats, ota_*, ctl); otad runs the
 * sequence. While the MCU is in its bootloader the forward bus is closed
 * (-ENXIO) and every forward attempt re-checks the version register, so the
 * bus reopens by itself when the application is back.
 *
 * Wire notes (fw 0.31+):
 *   - stage write is [0x38 tgt wlen rlen wbuf...]: the register pointer
 *     walks 0x38->0x39->0x3A then PARKS on WBUF(0x3B) for the payload.
 *   - GO ([0x3C 0x5A]) must be its own transaction — after the WBUF park
 *     the pointer never reaches 0x3C inside the staging burst (this is the
 *     wire fix vs the SAMD21 original, whose unconditional pointer walk
 *     silently corrupts wlen>1 staging).
 *   - result read is one combined transfer from FWD_STAT: the pointer
 *     walks 0x3D->0x3E then parks on RBUF(0x3F), so [stat reslen data...]
 *     arrives in a single poll.
 *   - never a zero-length write: the sunxi TWI controller misprograms that
 *     case and stalls for its full 3 s timeout (SAMD21 SPEC §2.2).
 *   - register reads for the sysfs side are two transfers with a STOP
 *     between: pointer, then data.
 *
 * Bus number: dynamic via i2c_add_adapter, pinned by a DT alias
 * (aliases { i2cN = &py32_bridge; }) — Allwinner VIN looks adapters up
 * by NUMBER (sensorN_twi_cci_id), so the alias is what makes the DT seat
 * work. Absent alias = next free number.
 */
#include <linux/module.h>
#include <linux/i2c.h>
#include <linux/mutex.h>
#include <linux/delay.h>
#include <linux/sysfs.h>
#include <linux/string.h>

#include "py32-i2c-bridge.h"

#define PY32_BRIDGE_NAME	"py32-i2c-bridge"

/* forward mailbox registers */
#define RG_REG_FWD_TGT		0x38
#define RG_REG_FWD_WCNT		0x39
#define RG_REG_FWD_RCNT		0x3a
#define RG_REG_FWD_WBUF		0x3b
#define RG_REG_FWD_GO		0x3c
#define RG_REG_FWD_STAT		0x3d
#define RG_REG_FWD_RESLEN	0x3e
#define RG_REG_FWD_RBUF		0x3f

#define RG_FWD_GO_KEY		0x5a
#define RG_FWD_STAT_BUSY	0x01
#define RG_FWD_STAT_DONE	0x02
#define RG_FWD_STAT_ERR		0x04

#define PY32_FWD_MAX_XFER	31	/* mailbox phase cap (fw truth; raising
					 * it in fw broke the MCU — long writes are
					 * chunked in master_xfer instead) */
#define PY32_FWD_POLL_MS	50
#define PY32_MIN_VERSION	0x30	/* mailbox generation; the bootloader answers 0x10 */

struct py32_stats {
	unsigned long xfers;		/* mailbox cycles started */
	unsigned long nack;		/* the sensor did not ACK (-ENXIO) */
	unsigned long timeout;		/* MCU busy past the poll budget */
	unsigned long corrupt;		/* result length mismatch (-EIO) */
	unsigned long bus_err;		/* TWI-level failures on the physical bus */
	unsigned long again;		/* of those, returned as -EAGAIN for the core to retry */
	unsigned long boot_rejects;	/* forward xfers refused: MCU in its bootloader */
};

struct py32_bridge {
	struct i2c_client *client;
	struct mutex lock;		/* one mailbox cycle at a time */
	struct i2c_adapter adap;	/* downstream: camera-2 segment */
	u8 version;
	u32 build;
	bool in_boot;			/* MCU is in its bootloader: forward bus closed */
	u8 uid[12];			/* the chip's unique ID, read once (fw 0x53 on) */
	bool uid_ok;
	u16 tflash_ms;			/* pacing the MCU advertises */
	u16 terase_ms;
	ktime_t last_xfer_ns;		/* end of our last transaction on the bus */
	struct py32_stats stats;
};

static struct py32_bridge *g_bridge;	/* single instance on this board */

/* ── raw mailbox access (caller holds priv->lock) ────────────────────── */

/*
 * The sunxi TWI reports a slave that stretches too long or drops an ACK as
 * -EINVAL / -ETIME / -EBUSY. On this bus they are transient by nature — the
 * MCU re-inits its slave, or stalls for a flash op in the bootloader. Hand
 * them to the i2c core as -EAGAIN so its retry loop really retries
 * (adap.retries was inert before: the core only retries -EAGAIN).
 */
static int py32_bus_err(struct py32_bridge *priv, int ret)
{
	priv->stats.bus_err++;
	switch (ret) {
	case -EINVAL:
	case -ETIME:
	case -EBUSY:
	case -EAGAIN:
	case -ENXIO:
		priv->stats.again++;
		return -EAGAIN;
	default:
		return ret;
	}
}

/*
 * Every transaction to the MCU goes through here. The MCU resets its
 * address comparator at each STOP and is blind for some ten µs — a START in
 * that time is lost — so the driver keeps PY32_T_STOP_US of silence between
 * its own transfers (a pacing rule of the protocol, like the flash waits).
 * Back-to-back kernel transfers turn around in 20-50 µs, so the wait is
 * short and busy: nothing else could use the CPU well for that long anyway.
 */
static int mcu_xfer(struct py32_bridge *priv, struct i2c_msg *msgs, int num)
{
	ktime_t now = ktime_get();
	s64 quiet_us = ktime_to_us(ktime_add_us(priv->last_xfer_ns,
						PY32_T_STOP_US)) - ktime_to_us(now);
	int ret;

	if (priv->last_xfer_ns && quiet_us > 0 && quiet_us <= PY32_T_STOP_US)
		udelay(quiet_us);
	ret = i2c_transfer(priv->client->adapter, msgs, num);
	priv->last_xfer_ns = ktime_get();
	return ret;
}

/* pointer write, STOP, then the read */
static int mb_read(struct py32_bridge *priv, u8 reg, u8 *buf, size_t len)
{
	struct i2c_client *client = priv->client;
	struct i2c_msg m[2];
	int ret;

	m[0].addr = client->addr;
	m[0].flags = 0;
	m[0].len = 1;
	m[0].buf = &reg;
	ret = mcu_xfer(priv, &m[0], 1);
	if (ret != 1)
		return py32_bus_err(priv, ret);
	m[1].addr = client->addr;
	m[1].flags = I2C_M_RD;
	m[1].len = len;
	m[1].buf = buf;
	ret = mcu_xfer(priv, &m[1], 1);
	return ret == 1 ? 0 : py32_bus_err(priv, ret);
}

/* one transaction: the register pointer, then the bytes */
static int mb_write(struct py32_bridge *priv, u8 reg, const u8 *buf, size_t len)
{
	struct i2c_client *client = priv->client;
	u8 all[1 + PY32_PAGE_SIZE];
	struct i2c_msg m;
	int ret;

	if (len > PY32_PAGE_SIZE)
		return -EINVAL;
	all[0] = reg;
	memcpy(&all[1], buf, len);
	m.addr = client->addr;
	m.flags = 0;
	m.len = 1 + len;
	m.buf = all;
	ret = mcu_xfer(priv, &m, 1);
	return ret == 1 ? 0 : py32_bus_err(priv, ret);
}

static u32 le32(const u8 *p)
{
	return p[0] | (p[1] << 8) | (p[2] << 16) | ((u32)p[3] << 24);
}

/* ── mailbox cycle ───────────────────────────────────────────────────── */

static const char *py32_why(int ret)
{
	switch (ret) {
	case -ENXIO:	return "sensor NACK";
	case -EAGAIN:	return "bus error, retried";
	case -ETIMEDOUT: return "mailbox busy";
	case -EIO:	return "bad result length";
	default:	return "?";
	}
}

/*
 * One downstream transaction through the mailbox: stage (own transaction,
 * pointer parks on WBUF), arm (own transaction), then poll the parked
 * [stat reslen data...] window until the MCU's main loop finishes.
 */
static int py32_fwd_xfer(struct py32_bridge *priv, u16 addr,
			 const u8 *wbuf, u16 wlen, u8 *rbuf, u16 rlen)
{
	struct i2c_client *client = priv->client;
	u8 stage[4 + PY32_FWD_MAX_XFER];
	u8 go[2] = { RG_REG_FWD_GO, RG_FWD_GO_KEY };
	u8 poll = RG_REG_FWD_STAT;
	u8 res[2 + PY32_FWD_MAX_XFER];
	struct i2c_msg msgs[2];
	unsigned long deadline;
	int ret, i;
	u8 v;

	if (wlen > PY32_FWD_MAX_XFER || rlen > PY32_FWD_MAX_XFER)
		return -EOPNOTSUPP;

	stage[0] = RG_REG_FWD_TGT;
	stage[1] = addr & 0x7f;
	stage[2] = (u8)wlen;
	stage[3] = (u8)rlen;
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
	if (priv->in_boot) {
		/* closed while the MCU runs its bootloader; one register read
		 * per attempt reopens the bus as soon as the application is back */
		if (mb_read(priv, PY32_REG_VERSION, &v, 1) == 0 &&
		    v != PY32_BOOT_VERSION) {
			priv->in_boot = false;
			priv->version = v;
		} else {
			priv->stats.boot_rejects++;
			ret = -ENXIO;
			goto out;
		}
	}
	priv->stats.xfers++;

	/* stage and GO as SEPARATE transfers (STOP between): the MCU parks
	 * its write pointer on WBUF so GO needs a fresh pointer anyway, and
	 * bench 2026-11-10 showed the PY32 clone slave (comparator defect)
	 * misbehaves under repeated-start shapes — separate transactions are
	 * the exact shape the manual clean path used. */
	ret = mcu_xfer(priv, &msgs[0], 1);
	if (ret != 1) {
		ret = py32_bus_err(priv, ret);
		goto out;
	}
	ret = mcu_xfer(priv, &msgs[1], 1);
	if (ret != 1) {
		ret = py32_bus_err(priv, ret);
		goto out;
	}

	res[0] = RG_FWD_STAT_BUSY;
	deadline = jiffies + msecs_to_jiffies(PY32_FWD_POLL_MS);
	while (time_before(jiffies, deadline)) {
		msgs[0].len = 1;
		msgs[0].buf = &poll;
		msgs[1].flags = I2C_M_RD;
		msgs[1].len = 2 + rlen;
		msgs[1].buf = res;

		ret = mcu_xfer(priv, msgs, 2);
		if (ret != 2) {
			ret = py32_bus_err(priv, ret);
			goto out;
		}
		if (res[0] == 0xff && res[1] == 0xff) {
			/* the bootloader answers 0xFF where the application keeps STAT */
			priv->in_boot = true;
			priv->stats.boot_rejects++;
			dev_info(&client->dev,
				 "bridge is in its bootloader: forward bus closed until the application is back\n");
			ret = -ENXIO;
			goto out;
		}
		if (!(res[0] & RG_FWD_STAT_BUSY))
			goto done;
		usleep_range(400, 800);
	}
	ret = -ETIMEDOUT;
	priv->stats.timeout++;
	goto out;

done:
	if (res[0] & RG_FWD_STAT_ERR) {
		ret = -ENXIO;
		priv->stats.nack++;
	} else if (res[1] != rlen) {
		dev_err_ratelimited(&client->dev,
			"reslen mismatch: got %u want %u (stat=%02x stale DONE?)\n",
			res[1], rlen, res[0]);
		ret = -EIO;
		priv->stats.corrupt++;
	} else {
		ret = 0;
	}
out:
	mutex_unlock(&priv->lock);
	if (ret)
		return ret;
	memcpy(rbuf, &res[2], rlen);
	return 0;
}

/* ── downstream adapter ──────────────────────────────────────────────── */

static int py32_fwd_master_xfer(struct i2c_adapter *adap, struct i2c_msg *msgs,
				int num)
{
	struct py32_bridge *priv = adap->algo_data;
	int __ret;

	dev_dbg(&adap->dev, "xfer in: num=%d a0=%02x f0=%02x l0=%d l1=%d\n",
		num, msgs[0].addr, msgs[0].flags, msgs[0].len,
		num > 1 ? msgs[1].len : -1);

	/* One combined transaction per GO: write phase, repeated START, read
	 * phase — exactly the shapes i2c clients use on a control bus. */
	switch (num) {
	case 1:
		if (msgs[0].flags & I2C_M_RD) {
			__ret = py32_fwd_xfer(priv, msgs[0].addr, NULL, 0,
					      msgs[0].buf, msgs[0].len);
			goto out1;
		}
		/* Long writes (vin's cci continuous helper: 2 reg bytes +
		 * up to 32 vals) exceed the mailbox's 31-byte phase cap —
		 * and raising the cap in fw broke the MCU (bench 2026-11-11,
		 * read storm until reflash). Split instead: the message is
		 * [reg_hi reg_lo vals...] for a CONSECUTIVE run, so each
		 * chunk carries its own 16-bit start register and the sensor
		 * auto-increments exactly as before. */
		if (msgs[0].len > PY32_FWD_MAX_XFER) {
			u16 reg = (msgs[0].buf[0] << 8) | msgs[0].buf[1];
			int off = 2;
			u8 chunk[PY32_FWD_MAX_XFER];

			while (off < msgs[0].len) {
				int n = min((int)PY32_FWD_MAX_XFER - 2,
					    msgs[0].len - off);

				chunk[0] = reg >> 8;
				chunk[1] = reg;
				memcpy(&chunk[2], msgs[0].buf + off, n);
				__ret = py32_fwd_xfer(priv, msgs[0].addr,
						      chunk, n + 2, NULL, 0);
				if (__ret)
					goto out1;
				off += n;
				reg += n;
			}
			goto out1;
		}
		__ret = py32_fwd_xfer(priv, msgs[0].addr, msgs[0].buf,
				      msgs[0].len, NULL, 0);
out1:
		if (__ret)
			dev_err_ratelimited(&adap->dev,
				"xfer FAIL a=%02x w=%d ret=%d (%s) reg=%04x:%02x\n",
				msgs[0].addr, msgs[0].len, __ret, py32_why(__ret),
				msgs[0].len >= 2 ? (msgs[0].buf[0] << 8) | msgs[0].buf[1] : 0,
				msgs[0].len >= 3 ? msgs[0].buf[2] : 0);
		return __ret ?: 1;
	case 2:
		if ((msgs[0].flags & I2C_M_RD) || !(msgs[1].flags & I2C_M_RD))
			break;
		__ret = py32_fwd_xfer(priv, msgs[0].addr, msgs[0].buf,
				      msgs[0].len, msgs[1].buf, msgs[1].len);
		if (__ret)
			dev_err_ratelimited(&adap->dev,
				"xfer2 FAIL a=%02x w=%d ret=%d (%s)\n",
				msgs[0].addr, msgs[0].len, __ret, py32_why(__ret));
		return __ret ?: 2;
	}
	dev_err_ratelimited(&adap->dev, "EOPNOTSUPP shape num=%d\n", num);
	return -EOPNOTSUPP;
}

static u32 py32_fwd_func(struct i2c_adapter *adap)
{
	return I2C_FUNC_I2C | I2C_FUNC_SMBUS_EMUL;
}

static const struct i2c_algorithm py32_fwd_algo = {
	.master_xfer = py32_fwd_master_xfer,
	.functionality = py32_fwd_func,
};

/* ── batch-replay table write (protocol v2) ──────────────────────────── */

/*
 * Replay a register table behind the master's back: the host streams
 * [reg_hi reg_lo val] triplets into the MCU's RAM collector, then ONE
 * replay GO executes the whole table at the local bus speed. The 525-reg
 * FAE table register-at-a-time died under burst (fwd_ok=10/fwd_err=112,
 * bench 2026-11-10); this takes those 525 master cycles out of the wire.
 */
int py32_bridge_batch_write(u8 target, const u8 *trip, size_t n_ent)
{
	struct py32_bridge *priv = g_bridge;
	struct i2c_client *client;
	u8 buf[1 + 30];
	struct i2c_msg msg;
	size_t off = 0;
	unsigned long deadline;
	u8 poll = RG_REG_FWD_STAT, res[2];
	int ret;

	if (!priv)
		return -ENODEV;
	client = priv->client;

	mutex_lock(&priv->lock);
	if (priv->in_boot) {
		ret = -ENXIO;
		goto out;
	}

	buf[0] = 0x40; buf[1] = 0x01;			/* BATCH_CTRL: collect */
	msg.addr = client->addr; msg.flags = 0;
	msg.len = 2; msg.buf = buf;
	ret = mcu_xfer(priv, &msg, 1);
	if (ret != 1)
		goto bus;

	buf[0] = RG_REG_FWD_TGT; buf[1] = target;	/* target for replay */
	msg.len = 2;
	ret = mcu_xfer(priv, &msg, 1);
	if (ret != 1)
		goto bus;

	while (off < n_ent * 3) {			/* chunked triplets */
		size_t n = min((size_t)30, n_ent * 3 - off);
		buf[0] = 0x43;				/* BATCH_WBUF parks */
		memcpy(&buf[1], trip + off, n);
		msg.len = 1 + n;
		ret = mcu_xfer(priv, &msg, 1);
		if (ret != 1)
			goto bus;
		off += n;
	}

	buf[0] = 0x40; buf[1] = RG_FWD_GO_KEY;		/* BATCH_CTRL: replay */
	msg.len = 2;
	ret = mcu_xfer(priv, &msg, 1);
	if (ret != 1)
		goto bus;

	deadline = jiffies + msecs_to_jiffies(1000);	/* 525 regs ~ 60 ms */
	while (time_before(jiffies, deadline)) {
		struct i2c_msg pmsg[2] = { { 0 }, { 0 } };

		pmsg[0].addr = client->addr; pmsg[0].len = 1; pmsg[0].buf = &poll;
		pmsg[1].addr = client->addr; pmsg[1].flags = I2C_M_RD;
		pmsg[1].len = 2; pmsg[1].buf = res;
		/* two separate transfers: the clone slave wants STOPs */
		ret = mcu_xfer(priv, &pmsg[0], 1);
		if (ret != 1)
			goto bus;
		ret = mcu_xfer(priv, &pmsg[1], 1);
		if (ret != 1)
			goto bus;
		if (!(res[0] & RG_FWD_STAT_BUSY)) {
			ret = (res[0] & RG_FWD_STAT_ERR) ? -ENXIO : 0;
			goto out;
		}
		usleep_range(2000, 3000);
	}
	ret = -ETIMEDOUT;
	goto out;
bus:
	ret = py32_bus_err(priv, ret);
out:
	mutex_unlock(&priv->lock);
	return ret;
}
EXPORT_SYMBOL_GPL(py32_bridge_batch_write);

/* ── sysfs: what the MCU reports about itself ────────────────────────── */

/* version, build, slot picture; also refreshes the cached boot-mode flag */
static int py32_refresh(struct py32_bridge *priv, u8 *version, u32 *build,
			u8 *state, u8 *strikes, u8 *cause)
{
	u8 b[4];
	int ret;

	ret = mb_read(priv, PY32_REG_VERSION, version, 1);
	if (ret)
		return ret;
	ret = mb_read(priv, PY32_REG_BUILD_ID, b, 4);
	if (ret)
		return ret;
	*build = le32(b);
	ret = mb_read(priv, PY32_REG_FW_STATE, state, 1);
	if (ret)
		return ret;
	ret = mb_read(priv, PY32_REG_STRIKES, strikes, 1);
	if (ret)
		return ret;
	ret = mb_read(priv, PY32_REG_RESET_CAUSE, cause, 1);
	if (ret)
		return ret;

	priv->version = *version;
	priv->build = *build;
	priv->in_boot = (*version == PY32_BOOT_VERSION);
	return 0;
}

static ssize_t fw_state_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	struct py32_bridge *priv = dev_get_drvdata(dev);
	u8 version, state, strikes, cause;
	u32 build;
	int ret;

	mutex_lock(&priv->lock);
	ret = py32_refresh(priv, &version, &build, &state, &strikes, &cause);
	mutex_unlock(&priv->lock);
	if (ret)
		return ret;

	return sysfs_emit(buf,
		"version=0x%02x build=%08x a_valid=%d b_valid=%d active=%c boot=%d trial=%d strikes=%u cause=0x%02x\n",
		version, build, state & 0x01, (state >> 1) & 0x01,
		(state & 0x04) ? 'B' : 'A', (state >> 3) & 0x01,
		(state >> 4) & 0x01, strikes, cause);
}
static DEVICE_ATTR_RO(fw_state);

static ssize_t fw_version_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct py32_bridge *priv = dev_get_drvdata(dev);
	u8 version, state, strikes, cause;
	u32 build;
	int ret;

	mutex_lock(&priv->lock);
	ret = py32_refresh(priv, &version, &build, &state, &strikes, &cause);
	mutex_unlock(&priv->lock);
	if (ret)
		return ret;
	return sysfs_emit(buf, "0x%02x\n", version);
}
static DEVICE_ATTR_RO(fw_version);

/* the chip's factory unique ID: a plain register read on fw 0x53 and up
 * (older firmware and the bootloader answer 0xFF there). Read once — it
 * never changes and the read costs two transfers on the sensor's bus */
static ssize_t chip_id_show(struct device *dev,
			    struct device_attribute *attr, char *buf)
{
	struct py32_bridge *priv = dev_get_drvdata(dev);
	u8 version, state, strikes, cause;
	u32 build;
	int ret = 0;

	mutex_lock(&priv->lock);
	if (!priv->uid_ok) {
		u8 id[12];
		int blank = 1;

		ret = py32_refresh(priv, &version, &build, &state, &strikes,
				   &cause);
		if (!ret && priv->in_boot)
			ret = -ENXIO;
		if (!ret)
			ret = mb_read(priv, PY32_REG_UID, id, sizeof(id));
		for (int i = 0; i < (int)sizeof(id); i++)
			blank &= id[i] == 0xff;
		if (!ret && blank)
			ret = -ENXIO;		/* firmware without the register */
		if (!ret) {
			memcpy(priv->uid, id, sizeof(id));
			priv->uid_ok = true;
		}
	}
	mutex_unlock(&priv->lock);
	if (ret)
		return ret;
	return sysfs_emit(buf, "%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x\n",
			  priv->uid[0], priv->uid[1], priv->uid[2], priv->uid[3],
			  priv->uid[4], priv->uid[5], priv->uid[6], priv->uid[7],
			  priv->uid[8], priv->uid[9], priv->uid[10], priv->uid[11]);
}
static DEVICE_ATTR_RO(chip_id);

/* MCU counters: new diagnostics block + the fw 0.4C diag page */
static ssize_t diag_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	struct py32_bridge *priv = dev_get_drvdata(dev);
	u8 d[6], f[10];
	u16 uptime, fwd_ok;
	u8 wr, rd;
	int ret;

	mutex_lock(&priv->lock);
	ret = mb_read(priv, PY32_REG_DIAG, d, 6);
	if (!ret)
		ret = mb_read(priv, PY32_REG_LASTPAGE, f, 10);
	if (!ret) {
		/* the write/read byte counters are 16-bit: one byte each */
		wr = f[6];
		rd = f[7];
	}
	mutex_unlock(&priv->lock);
	if (ret)
		return ret;

	uptime = f[0] | (f[1] << 8);
	fwd_ok = f[2] | (f[3] << 8);
	return sysfs_emit(buf,
		"uptime=%u fwd_ok=%u fwd_err=%u recoveries=%u wr_txn=%u rd_txn=%u cause=0x%02x bus_rescue=%u rearms=%u berr=%u arlo=%u ovr=%u wd_boots=%u last_run_s=%u\n",
		uptime, fwd_ok, f[4], f[5], wr, rd, f[8], f[9],
		d[0], d[1], d[2], d[3], d[4], d[5]);
}
static DEVICE_ATTR_RO(diag);

static ssize_t stats_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct py32_bridge *priv = dev_get_drvdata(dev);

	return sysfs_emit(buf,
		"xfers=%lu nack=%lu timeout=%lu corrupt=%lu bus_err=%lu retried=%lu boot_rejects=%lu\n",
		priv->stats.xfers, priv->stats.nack, priv->stats.timeout,
		priv->stats.corrupt, priv->stats.bus_err, priv->stats.again,
		priv->stats.boot_rejects);
}
static DEVICE_ATTR_RO(stats);

static ssize_t ota_status_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct py32_bridge *priv = dev_get_drvdata(dev);
	u8 s[6], t[4];
	u16 ms;
	int ret;

	mutex_lock(&priv->lock);
	if (!priv->in_boot) {
		mutex_unlock(&priv->lock);
		return -ENXIO;
	}
	ret = mb_read(priv, PY32_REG_OTA_STATE, s, 6);
	if (!ret)
		ret = mb_read(priv, PY32_REG_OTA_BUFLEN, t, 4);
	if (!ret) {
		ms = t[2];
		if (ms >= 1 && ms <= 200)
			priv->tflash_ms = ms;
		ms = t[3];
		if (ms >= 1 && ms <= 200)
			priv->terase_ms = ms;
	}
	mutex_unlock(&priv->lock);
	if (ret)
		return ret;

	return sysfs_emit(buf, "state=%u error=%u offset=%u buflen=%u tflash=%u terase=%u\n",
		s[0], s[1], le32(&s[2]), t[0], priv->tflash_ms, priv->terase_ms);
}
static DEVICE_ATTR_RO(ota_status);

/*
 * "begin <size> <crc32>" | "flash" | "finalize" | "abort" | "activate".
 * The lock is held across the MCU's flash work so no other client lands a
 * transaction while the core is stalled (it cannot answer then).
 */
static ssize_t ota_cmd_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct py32_bridge *priv = dev_get_drvdata(dev);
	unsigned int size, crc;
	u8 v[4], cmd;
	int ret;

	mutex_lock(&priv->lock);
	if (!priv->in_boot) {
		ret = -ENXIO;
		goto out;
	}
	if (sysfs_streq(buf, "flash")) {
		cmd = PY32_OTA_CMD_FLASH;
	} else if (sysfs_streq(buf, "finalize")) {
		cmd = PY32_OTA_CMD_FINALIZE;
	} else if (sysfs_streq(buf, "abort")) {
		cmd = PY32_OTA_CMD_ABORT;
	} else if (sysfs_streq(buf, "activate")) {
		cmd = PY32_OTA_CMD_ACTIVATE;
	} else if (sscanf(buf, "begin %u %u", &size, &crc) == 2) {
		v[0] = size; v[1] = size >> 8; v[2] = size >> 16; v[3] = size >> 24;
		ret = mb_write(priv, PY32_REG_OTA_SIZE, v, 4);
		if (ret)
			goto out;
		v[0] = crc; v[1] = crc >> 8; v[2] = crc >> 16; v[3] = crc >> 24;
		ret = mb_write(priv, PY32_REG_OTA_CRC, v, 4);
		if (ret)
			goto out;
		cmd = PY32_OTA_CMD_BEGIN;
	} else {
		ret = -EINVAL;
		goto out;
	}

	ret = mb_write(priv, PY32_REG_OTA_CMD, &cmd, 1);
	if (ret)
		goto out;
	if (cmd == PY32_OTA_CMD_FLASH)
		msleep(max_t(u16, priv->tflash_ms, PY32_T_FLASH_MS));
	else if (cmd == PY32_OTA_CMD_BEGIN)
		msleep(PY32_T_ERASE_ALL_MS);
	ret = count;
out:
	mutex_unlock(&priv->lock);
	return ret;
}
static DEVICE_ATTR_WO(ota_cmd);

/* one page (or the last, shorter one) into the MCU's page buffer */
static ssize_t ota_data_store(struct file *filp, struct kobject *kobj,
			      struct bin_attribute *attr, char *buf,
			      loff_t pos, size_t count)
{
	struct device *dev = kobj_to_dev(kobj);
	struct py32_bridge *priv = dev_get_drvdata(dev);
	int ret;

	if (count == 0 || count > PY32_PAGE_SIZE || pos != 0)
		return -EINVAL;

	mutex_lock(&priv->lock);
	if (!priv->in_boot) {
		ret = -ENXIO;
		goto out;
	}
	ret = mb_write(priv, PY32_REG_OTA_DATA, buf, count);
	ret = ret ? ret : (int)count;
out:
	mutex_unlock(&priv->lock);
	return ret;
}
static struct bin_attribute bin_attr_ota_data =
	__BIN_ATTR(ota_data, (S_IWUSR | S_IWGRP), NULL, ota_data_store, PY32_PAGE_SIZE);

/* "stay" | "confirm" | "rollback" | "reset" — the application's commands */
static ssize_t ctl_store(struct device *dev, struct device_attribute *attr,
			 const char *buf, size_t count)
{
	struct py32_bridge *priv = dev_get_drvdata(dev);
	u8 v = 0, reg = PY32_REG_CMD;
	int ret;

	if (sysfs_streq(buf, "stay") || sysfs_streq(buf, "boot"))
		v = PY32_CMD_STAY_BOOT;
	else if (sysfs_streq(buf, "confirm"))
		v = PY32_CMD_CONFIRM;
	else if (sysfs_streq(buf, "rollback"))
		v = PY32_CMD_ROLLBACK;
	else if (sysfs_streq(buf, "reset"))
		v = PY32_RESET_KEY, reg = PY32_REG_RESET;
	else if (sysfs_streq(buf, "abort"))
		/* an abandoned upgrade session: the bootloader returns to its
		 * application (the application ignores the register) */
		v = PY32_OTA_CMD_ABORT, reg = PY32_REG_OTA_CMD;
	else
		return -EINVAL;

	mutex_lock(&priv->lock);
	ret = mb_write(priv, reg, &v, 1);
	mutex_unlock(&priv->lock);
	return ret ? ret : (ssize_t)count;
}
static DEVICE_ATTR_WO(ctl);

static struct attribute *py32_bridge_attrs[] = {
	&dev_attr_fw_state.attr,
	&dev_attr_fw_version.attr,
	&dev_attr_chip_id.attr,
	&dev_attr_diag.attr,
	&dev_attr_stats.attr,
	&dev_attr_ota_status.attr,
	&dev_attr_ota_cmd.attr,
	&dev_attr_ctl.attr,
	NULL,
};

static struct bin_attribute *py32_bridge_bin_attrs[] = {
	&bin_attr_ota_data,
	NULL,
};

static const struct attribute_group py32_bridge_group = {
	.attrs = py32_bridge_attrs,
	.bin_attrs = py32_bridge_bin_attrs,
};

static const struct attribute_group *py32_bridge_groups[] = {
	&py32_bridge_group,
	NULL,
};

/* ── probe / remove ──────────────────────────────────────────────────── */

static int py32_bridge_probe(struct i2c_client *client)
{
	struct py32_bridge *priv;
	u8 id, ver, b[4];
	int ret;

	priv = devm_kzalloc(&client->dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->client = client;
	mutex_init(&priv->lock);
	priv->tflash_ms = PY32_T_FLASH_MS;
	priv->terase_ms = PY32_T_ERASE_MS;
	i2c_set_clientdata(client, priv);
	g_bridge = priv;

	/* Identify before registering the bus: an absent MCU or a stale
	 * pre-mailbox firmware must fail the probe cleanly. The bootloader
	 * (0x10) is a valid answer: the module is recoverable, not absent. */
	ret = i2c_smbus_read_byte_data(client, PY32_REG_ID);
	if (ret < 0)
		return dev_err_probe(&client->dev, ret,
				     "no response at 0x%02x\n", client->addr);
	id = (u8)ret;
	if (id != client->addr)
		return dev_err_probe(&client->dev, -ENODEV,
				     "ID says 0x%02x, expected 0x%02x\n",
				     id, client->addr);

	ret = i2c_smbus_read_byte_data(client, PY32_REG_VERSION);
	if (ret < 0)
		return ret;
	ver = (u8)ret;
	if (ver < PY32_MIN_VERSION && ver != PY32_BOOT_VERSION)
		return dev_err_probe(&client->dev, -ENODEV,
				     "fw 0x%02x predates the mailbox protocol\n",
				     ver);
	priv->version = ver;
	priv->in_boot = (ver == PY32_BOOT_VERSION);

	ret = i2c_smbus_read_i2c_block_data(client, PY32_REG_BUILD_ID, 4, b);
	if (ret == 4)
		priv->build = le32(b);

	priv->adap.owner = THIS_MODULE;
	priv->adap.algo = &py32_fwd_algo;
	priv->adap.algo_data = priv;
	priv->adap.dev.parent = &client->dev;
	priv->adap.dev.of_node = client->dev.of_node;
	priv->adap.retries = 2;
	strscpy(priv->adap.name, PY32_BRIDGE_NAME "-fwd", sizeof(priv->adap.name));

	/* dynamic number, pinned by a DT alias (aliases { i2cN = &py32 }) */
	ret = i2c_add_adapter(&priv->adap);
	if (ret)
		return dev_err_probe(&client->dev, ret,
				     "adapter registration failed\n");

	dev_info(&client->dev,
		 "camera-2 forward bus registered (fw 0x%02x%s, build %08x, %s)\n",
		 ver, priv->in_boot ? ", in its bootloader" : "",
		 priv->build, dev_name(&priv->adap.dev));
	return 0;
}

static void py32_bridge_remove(struct i2c_client *client)
{
	struct py32_bridge *priv = i2c_get_clientdata(client);

	i2c_del_adapter(&priv->adap);
	if (g_bridge == priv)
		g_bridge = NULL;
}

static const struct of_device_id py32_bridge_of_match[] = {
	{ .compatible = "regoggles,py32-i2c-bridge" },
	{ }
};
MODULE_DEVICE_TABLE(of, py32_bridge_of_match);

static struct i2c_driver py32_bridge_driver = {
	.driver = {
		.name = PY32_BRIDGE_NAME,
		.of_match_table = py32_bridge_of_match,
		.dev_groups = py32_bridge_groups,
	},
	.probe = py32_bridge_probe,
	.remove = py32_bridge_remove,
};
module_i2c_driver(py32_bridge_driver);

MODULE_AUTHOR("reGoggles EVT2 bring-up");
MODULE_DESCRIPTION("PY32F031 camera-2 I2C forward bridge (mailbox protocol) + bootloader upgrade access");
MODULE_LICENSE("GPL");
