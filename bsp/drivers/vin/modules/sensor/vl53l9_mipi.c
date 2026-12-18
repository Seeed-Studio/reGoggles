// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * A V4L2 driver for the ST VL53L9CX ToF sensor on the V881 VIN pipeline
 * (reGoggles overlay).
 *
 * Ported from ST's RPi subdev driver vl53l9-0.15 (Simon Chopard, ST,
 * GPL-2.0) onto the Allwinner VIN sensor framework: the register map,
 * firmware-patch protocol, profile tables and boot/stream command
 * sequence are ST's verbatim (with compound-literal reg types relaxed
 * to plain constants); the I2C layer keeps ST's raw i2c_transfer
 * approach (16-bit BE register address + little-endian payload of
 * mixed 8/16/32-bit width, 64-byte chunks) because the VIN cci helpers
 * only support fixed-width accesses; the subdev registration follows
 * the sc1220iot_mipi.c pattern (cci_dev_probe_helper + VIN_INIT_DRIVERS).
 *
 * Hardware (EVT2, TOF Adapter FPC 20260917 census):
 *   - I2C 7-bit 0x29 on TWI1 (shared with the camera2 seat — both are
 *     wired direct to the bus, only the MIPI pairs go through TMUX646).
 *   - XSHUT driven from PH6 through inverting Q3 NMOS: PH6 HIGH pulls
 *     XSHUT LOW (chip held in reset); PH6 LOW = running.
 *   - Reference clock MCLK1 (PA13, shared seat line) at 12 MHz.
 *   - 1-lane MIPI CSI-B through TMUX646 Port B: OE/ = PL0 (LOW enables
 *     the mux), SEL = PD6 (HIGH = Port B/TOF, LOW = Port A/camera2).
 *   - Output: 100x148 GREY RAW8 (MIPI DT 0x2a), 1 Gbps/lane DDR
 *     (link freq 500 MHz), 30 fps ranging profile.
 *
 * Bring-up state: driver compiled, not yet board-verified.
 */
#include <linux/init.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/i2c.h>
#include <linux/delay.h>
#include <linux/videodev2.h>
#include <linux/clk.h>
#include <linux/bits.h>
#include <linux/bitfield.h>
#include <linux/iopoll.h>
#include <asm/unaligned.h>
#include <media/v4l2-device.h>
#include <media/v4l2-mediabus.h>
#include <linux/io.h>

#include "../../utility/vin_log.h"
#include "camera.h"
#include "sensor_helper.h"

/* ST firmware patch blob (9865 bytes, rev 2.17) — verbatim */
#include "vl53l9_patch.c"

MODULE_AUTHOR("reGoggles (ported from ST vl53l9-0.15)");
MODULE_DESCRIPTION("V881 VIN driver for the VL53L9CX ToF sensor");
MODULE_LICENSE("GPL v2");

#define SENSOR_NUM	0x1
#define SENSOR_NAME	"vl53l9_mipi"

/*
 * EXTCLK the MCLK1 pad must drive: 12 MHz (ST pcb1637b overlay
 * fixed-clock; ST driver warns on anything else). The VIN clock
 * driver supports the 12M integer divider path.
 */
#define TOF_MCLK	(12 * 1000 * 1000)

/*
 * Lane bit rate (DDR) the sensor programs from the CSI2_DATA_RATE
 * register: data_rate = 2 x 500 MHz link freq = 1000 Mbps/lane (ST
 * overlay link-frequencies = <500000000>). Field feeds the V881 MIPI
 * PHY timing (same semantic as sc1220iot mipi_bps).
 */
#define TOF_MIPI_BPS	(1000 * 1000 * 1000)

/* ------------------------------------------------------------------ */
/* VL53L9 register map (ST vl53l9-0.15, verbatim)			 */

#define VL53L9_STATUS_LINES_NB				1

#define VL53L9_REGBASE_REVISION_STATUS			0x0000
#define VL53L9_REGADDR_MODEL_ID		(VL53L9_REGBASE_REVISION_STATUS + 0x0000)
#define VL53L9_MODEL_ID				0x53334C39
#define VL53L9_REGADDR_ROM_REVISION	(VL53L9_REGBASE_REVISION_STATUS + 0x000a)

#define VL53L9_REGBASE_SENSOR_STATUS			0x0028
#define VL53L9_REGADDR_FRAME_COUNTER	(VL53L9_REGBASE_SENSOR_STATUS + 0x0000)
#define VL53L9_REGADDR_ERROR_CODE	(VL53L9_REGBASE_SENSOR_STATUS + 0x003c)
#define VL53L9_REGADDR_ERROR_STATUS	(VL53L9_REGBASE_SENSOR_STATUS + 0x003e)
#define VL53L9_REGFIELD_FW_ERROR			BIT(7)
#define VL53L9_REGFIELD_PLL_LOCK_ERROR			BIT(5)

#define VL53L9_REGBASE_FW_STATUS			0x008c
#define VL53L9_REGADDR_FSM		(VL53L9_REGBASE_FW_STATUS + 0x0000)
#define VL53L9_FSM_READY_TO_BOOT			0x1
#define VL53L9_FSM_STANDBY				0x2
#define VL53L9_FSM_STREAMING				0x3
#define VL53L9_REGADDR_COMMAND_ERROR	(VL53L9_REGBASE_FW_STATUS + 0x0001)

#define VL53L9_REGBASE_CONTROL				0x0400
#define VL53L9_REGADDR_COMMAND		(VL53L9_REGBASE_CONTROL + 0x0000)
#define VL53L9_COMMAND_NONE				0x0
#define VL53L9_COMMAND_BOOT				0x1
#define VL53L9_COMMAND_START_STREAM			0x2
#define VL53L9_COMMAND_STOP_STREAM			0x3

#define VL53L9_REGBASE_BOOT_SETTINGS			0x042c
#define VL53L9_REGADDR_EXT_CLOCK	(VL53L9_REGBASE_BOOT_SETTINGS + 0x0000)
#define VL53L9_EXT_CLOCK_12MHZ				(12 * 1000 * 1000)
#define VL53L9_REGADDR_SETTING_INSTALL_PATCH                                    \
					(VL53L9_REGBASE_BOOT_SETTINGS + 0x0004)

#define VL53L9_REGBASE_STANDBY_SETTINGS			0x0460
#define VL53L9_REGADDR_CSI2_DATA_RATE (VL53L9_REGBASE_STANDBY_SETTINGS + 0x0000)
#define VL53L9_REGADDR_CSI2_VIRTUAL_CHANNEL                                    \
				(VL53L9_REGBASE_STANDBY_SETTINGS + 0x0004)
#define VL53L9_REGADDR_CSI2_ISL	(VL53L9_REGBASE_STANDBY_SETTINGS + 0x0005)
#define VL53L9_REGFIELD_CSI2_ISL_FORCE_WIDTH			BIT(6)
#define VL53L9_REGFIELD_CSI2_ISL_DATA_TYPE			GENMASK(5, 0)
#define VL53L9_REGADDR_CSI2_FRAME_DATA_TYPE                                    \
				(VL53L9_REGBASE_STANDBY_SETTINGS + 0x0006)
#define VL53L9_REGADDR_RANGING_FREQ (VL53L9_REGBASE_STANDBY_SETTINGS + 0x000c)
#define VL53L9_REGADDR_CONTEXT_SELECTION                                       \
				(VL53L9_REGBASE_STANDBY_SETTINGS + 0x001a)
#define VL53L9_CONTEXT_SHORT				0
#define VL53L9_CONTEXT_LONG				1
#define VL53L9_REGADDR_MODE		(VL53L9_REGBASE_STANDBY_SETTINGS + 0x001b)
#define VL53L9_MODE_RANGING				0
#define VL53L9_MODE_INTENSITY				3
#define VL53L9_REGADDR_SYNCHRO	(VL53L9_REGBASE_STANDBY_SETTINGS + 0x001c)
#define VL53L9_SYNCHRO_AUTONOMOUS			2
#define VL53L9_REGADDR_FORMAT	(VL53L9_REGBASE_STANDBY_SETTINGS + 0x001d)
#define VL53L9_FORMAT_RATIO_WIDE			1
#define VL53L9_FORMAT_RATIO_SQUARE			0
#define VL53L9_REGADDR_FRAME_PERIOD (VL53L9_REGBASE_STANDBY_SETTINGS + 0x0020)
#define VL53L9_FRAME_PERIOD_100_FPS			10000
#define VL53L9_FRAME_PERIOD_30_FPS			33333
#define VL53L9_FRAME_PERIOD_10_FPS			100000
#define VL53L9_REGADDR_OUTPUT_IF (VL53L9_REGBASE_STANDBY_SETTINGS + 0x0024)
#define VL53L9_OUTPUT_IF_CSI2				0
#define VL53L9_REGADDR_CSI2_FRAME_WIDTH                                        \
				(VL53L9_REGBASE_STANDBY_SETTINGS + 0x0026)
#define VL53L9_REGADDR_CSI2_FRAME_HEIGHT                                       \
				(VL53L9_REGBASE_STANDBY_SETTINGS + 0x0028)
#define VL53L9_REGADDR_FRAME_SIG_MODE (VL53L9_REGBASE_STANDBY_SETTINGS + 0x002a)
#define VL53L9_FRAME_SIG_MODE_INTR_PAD			1
#define VL53L9_REGADDR_INTR_OUTPUT_MODE                                        \
				(VL53L9_REGBASE_STANDBY_SETTINGS + 0x002b)
#define VL53L9_INTR_PAD_MODE_CMOS			0
#define VL53L9_REGADDR_POWER_MODE (VL53L9_REGBASE_STANDBY_SETTINGS + 0x002c)
#define VL53L9_POWER_MODE_REGULAR			0
#define VL53L9_POWER_MODE_LOW				1
#define VL53L9_POWER_MODE_ULTRA_LOW			2
#define VL53L9_REGADDR_CAL_PROG_OFFSET_1TO5                                    \
				(VL53L9_REGBASE_STANDBY_SETTINGS + 0x0038)
#define VL53L9_REGADDR_CAL_PROG_OFFSET_6                                       \
				(VL53L9_REGBASE_STANDBY_SETTINGS + 0x003a)
#define VL53L9_REGADDR_CROP_PARAMS (VL53L9_REGBASE_STANDBY_SETTINGS + 0x0044)
#define VL53L9_REGFIELD_CROP_ENABLE			BIT(24)
#define VL53L9_REGFIELD_CROP_Y_OFFSET			GENMASK(23, 18)
#define VL53L9_REGFIELD_CROP_X_OFFSET			GENMASK(17, 12)
#define VL53L9_REGFIELD_CROP_Y_SIZE			GENMASK(11, 6)
#define VL53L9_REGFIELD_CROP_X_SIZE			GENMASK(5, 0)

#define VL53L9_STANDBY_CONTEXT_OFFSET(C)		((C) * 0x04)
#define VL53L9_STREAM_CONTEXT_OFFSET(C)			((C) * 0x80)

#define VL53L9_REGBASE_STANDBY_CONTEXT(C)                                      \
	(VL53L9_STANDBY_CONTEXT_OFFSET(C) + 0x04c4)
#define VL53L9_REGADDR_BINNING(C) (VL53L9_REGBASE_STANDBY_CONTEXT(C) + 0x0000)
#define VL53L9_REGADDR_DSS_MODE(C) (VL53L9_REGBASE_STANDBY_CONTEXT(C) + 0x0001)
#define VL53L9_DSS_MODE_DISABLE			0
#define VL53L9_DSS_MODE_LONG			1
#define VL53L9_DSS_MODE_SHORT			2
#define VL53L9_REGADDR_REPEAT(C) (VL53L9_REGBASE_STANDBY_CONTEXT(C) + 0x0002)

#define VL53L9_REGBASE_STREAM_CONTEXT(C)                                       \
	(VL53L9_STREAM_CONTEXT_OFFSET(C) + 0x04cc)
#define VL53L9_REGADDR_STEP_NUMBER(C)                                          \
	(VL53L9_REGBASE_STREAM_CONTEXT(C) + 0x0000)
#define VL53L9_REGADDR_VCSEL_CH0_STEP(N, C)                                    \
		(VL53L9_REGBASE_STREAM_CONTEXT(C) + (N) * 0x1 + 0x0001)
#define VL53L9_REGADDR_VCSEL_CH1_STEP(N, C)                                    \
		(VL53L9_REGBASE_STREAM_CONTEXT(C) + (N) * 0x1 + 0x0009)
#define VL53L9_REGADDR_BLANKING_STEP(N, C)                                     \
		(VL53L9_REGBASE_STREAM_CONTEXT(C) + (N) * 0x2 + 0x0012)
#define VL53L9_REGADDR_MAX_DITHERING_STEP(N, C)                                \
		(VL53L9_REGBASE_STREAM_CONTEXT(C) + (N) * 0x1 + 0x0022)
#define VL53L9_REGADDR_RTN_SHORT_OFFSET(C)                                     \
		(VL53L9_REGBASE_STREAM_CONTEXT(C) + 0x002e)
#define VL53L9_REGADDR_SWITCHOVER_DIST(C)                                      \
		(VL53L9_REGBASE_STREAM_CONTEXT(C) + 0x0030)
#define VL53L9_REGADDR_NB_SHOT_STEP(N, C)                                      \
		(VL53L9_REGBASE_STREAM_CONTEXT(C) + (N) * 0x4 + 0x0034)

#define VL53L9_REGBASE_DEBUG_SETTINGS			0x05cc
#define VL53L9_DEBUG_SETTINGS_SECTION_SIZE		0x011c
#define VL53L9_REGADDR_LDD_FW_BYPASS (VL53L9_REGBASE_DEBUG_SETTINGS + 0x0008)
#define VL53L9_REGADDR_INTENSITY_SPAD_SELECT                                   \
				(VL53L9_REGBASE_DEBUG_SETTINGS + 0x0009)
#define VL53L9_INTENSITY_SELECT_SPAD_1			1
#define VL53L9_INTENSITY_SPAD_SELECT_AUTO		4
#define VL53L9_REGADDR_DSS_OR_TREE_LIMIT(C)                                    \
		(VL53L9_REGBASE_DEBUG_SETTINGS +               \
		 VL53L9_STREAM_CONTEXT_OFFSET(C) + 0x000C)
#define VL53L9_REGADDR_DSS_AMB_WEIGHT(C)                                       \
		(VL53L9_REGBASE_DEBUG_SETTINGS +               \
		 VL53L9_STREAM_CONTEXT_OFFSET(C) + 0x0018)

#define VL53L9_REGBASE_OTP_MIRROR			0x06e8
#define VL53L9_OTP_MIRROR_SECTION_1_SIZE		0x0600
#define VL53L9_CUSTOM_OTP_MIRROR_SECTION_SIZE		0x0030
#define VL53L9_OTP_MIRROR_SECTION_2_SIZE		0x01d0
#define VL53L9_NVM_DATA_SIZE	(VL53L9_DEBUG_SETTINGS_SECTION_SIZE +         \
				 VL53L9_OTP_MIRROR_SECTION_1_SIZE +            \
				 VL53L9_CUSTOM_OTP_MIRROR_SECTION_SIZE +       \
				 VL53L9_OTP_MIRROR_SECTION_2_SIZE)

/* READY_TO_BOOT, 32kB */
#define VL53L9_REGADDR_FWPATCH				0x1800

#define VL53L9_REGBASE_SOC_CABDT			0xd500
#define VL53L9_REGADDR_CAB_ALGO_SCALE	(VL53L9_REGBASE_SOC_CABDT + 0x20)
#define VL53L9_REGFIELD_CAB_AMBIENT_ATTENUATION		GENMASK(27, 24)
#define VL53L9_REGADDR_CAB_DIST_SCALE	(VL53L9_REGBASE_SOC_CABDT + 0x24)
#define VL53L9_REGFIELD_CAB_SHORT_SCALE			GENMASK(31, 16)
#define VL53L9_REGFIELD_CAB_LONG_SCALE			GENMASK(15, 0)
#define VL53L9_REGADDR_CAB_LDD_PAD_CTRL	(VL53L9_REGBASE_SOC_CABDT + 0x40)
#define VL53L9_REGFIELD_CAB_APC_TIME			GENMASK(15, 12)
#define VL53L9_REGFIELD_CAB_APC_GATE_EN			BIT(8)

#define VL53L9_STEP_NUM_MAX				7

#define VL53L9_LONG_TIMEOUT_MS				200
#define VL53L9_TIMEOUT_MS				5

#define VL53L9_ROM_REVISION				0x202

#define VL53L9_I2C_CHUNK_MAX				64

/* ------------------------------------------------------------------ */
/* Profiles / usecases (ST vl53l9-0.15, verbatim tables)		 */

enum vl53l9_profile {
	VL53L9_AR_RANGE,
	VL53L9_AR_PRECISION,
	VL53L9_AF_RANGE,
	VL53L9_AF,
	VL53L9_INTENSITY,
	VL53L9_INTENSITY_ACTIVE,
	VL53L9_INTENSITY_MONO_SPAD,
	VL53L9_INTENSITY_ACTIVE_MONO_SPAD,
	VL53L9_PROFILE_NUMBER,
};

struct vl53l9_crop_param {
	u32 x_size : 6, y_size : 6, x_offset : 6, y_offset : 6, enable : 1;
};

struct vl53l9_step_config {
	u8 channel_0[VL53L9_STEP_NUM_MAX];
	u8 channel_1[VL53L9_STEP_NUM_MAX];
	u16 blanking[VL53L9_STEP_NUM_MAX];
	u8 dithering[VL53L9_STEP_NUM_MAX];
};

struct vl53l9_usecase {
	enum vl53l9_profile id;
	u16 expo_ms;
	struct vl53l9_crop_param crop_param;
	u8 mode;
	u8 power;
	u8 format;
	u32 frame_period_us;
	u8 context;
	u8 binning;
	u8 dss_mode;
	s16 cal_prog_offset_1_5;
	s16 cal_prog_offset_6;
	struct vl53l9_step_config step_cfg;
	u16 cab_short_dist_scale;
	u16 cab_long_dist_scale;
};

static const struct vl53l9_usecase vl53l9_configs[] = {
	{
		.id = VL53L9_AR_RANGE,
		.expo_ms = 8,
		.crop_param = { 0 },
		.mode = VL53L9_MODE_RANGING,
		.power = VL53L9_POWER_MODE_REGULAR,
		.format = VL53L9_FORMAT_RATIO_WIDE,
		.frame_period_us = VL53L9_FRAME_PERIOD_30_FPS,
		.context = VL53L9_CONTEXT_LONG,
		.cal_prog_offset_1_5 = -8,
		.cal_prog_offset_6 = -1,
		.binning = 2,
		.dss_mode = VL53L9_DSS_MODE_LONG,
		.step_cfg = {
			.channel_0 = { 1, 3, 13, 11, 0, 11, 0 },
			.channel_1 = { 2, 4, 14, 12, 0, 12, 0 },
			.blanking = { 296, 116, 54, 20, 0, 20, 0 },
			.dithering = { 31, 31, 31, 31, 31, 31, 0 },
		},
		.cab_short_dist_scale = 0x02ab,
		.cab_long_dist_scale = 0x0800,
	},
	{
		.id = VL53L9_AR_PRECISION,
		.expo_ms = 10,
		.crop_param = { 0 },
		.mode = VL53L9_MODE_RANGING,
		.power = VL53L9_POWER_MODE_ULTRA_LOW,
		.format = VL53L9_FORMAT_RATIO_WIDE,
		.frame_period_us = VL53L9_FRAME_PERIOD_30_FPS,
		.context = VL53L9_CONTEXT_SHORT,
		.cal_prog_offset_1_5 = 1,
		.cal_prog_offset_6 = 5,
		.binning = 2,
		.dss_mode = VL53L9_DSS_MODE_SHORT,
		.step_cfg = {
			.channel_0 = { 1, 3, 5, 11, 9, 9, 0 },
			.channel_1 = { 2, 4, 6, 12, 10, 10, 0 },
			.blanking = { 296, 116, 26, 20, 18, 18, 0 },
			.dithering = { 31, 31, 31, 31, 31, 31, 0 },
		},
		.cab_short_dist_scale = 0x0100,
		.cab_long_dist_scale = 0x0800,
	},
};

/* Which 100x149 usecase streams; module param (0 = AR Range, 1 = AR
 * Precision). The AF/Intensity profiles need different frame geometry
 * (crop/status lines) and stay unported until the base path is proven
 * on the board. */
static int tof_profile = VL53L9_AR_RANGE;
module_param(tof_profile, int, 0644);
MODULE_PARM_DESC(tof_profile, "100x149 usecase: 0=AR Range, 1=AR Precision");

/* CSI2 lane rate in Mbps. Written to CSI2_DATA_RATE as Mbps x 1e6 (the
 * register is in Hz — ST writes link_freqs[0]*2 = 1000000000 for its
 * 500 MHz overlay; found 2026-11-03 by diffing the ST driver) and
 * mirrored into the win mipi_bps (VIN settle timing derives from it). */
static int tof_rang_freq = 2000;	/* ST writes 2000 ("2 GHz" comment) —
					 * suspected CSI PLL divider: experiment */
module_param(tof_rang_freq, int, 0644);
MODULE_PARM_DESC(tof_rang_freq, "RANGING_FREQ reg 0x046c (default 2000)");
/* Frame period override in microseconds (0 = usecase default 30 fps).
 * Settable at runtime via sysfs; applied on every stream-on. The
 * datasheet claims up to 60 Hz capability (16667 us) — experiment.
 * NOTE: set via sysfs echo, NOT insmod args (busybox ignores them). */
static int tof_frame_period;
module_param(tof_frame_period, int, 0644);
MODULE_PARM_DESC(tof_frame_period, "frame period us override (0=table default; 16667=60fps)");
static int tof_frame_dt = 0x2a;	/* NATIVE MODE: RAW8 byte stream (Table 12
				 * payload, IPP-parseable). RAW12 worked for rate bring-up but
				 * its zone order is spatially scrambled + 12-bit clipped
				 * (bench 2026-11-03). NOTE: busybox insmod IGNORES module
				 * params (rc=0, param keeps its default) — the dt MUST be
				 * the compiled default: probe picks the VIN format table from
				 * it, and a sysfs echo later changes only the sensor regs,
				 * leaving table and wire mismatched (parser drops all rows).
				 * stream (needs the RAW8 format entry too — VIN
				 * assembles frames only on a matching table) */
module_param(tof_frame_dt, int, 0644);
MODULE_PARM_DESC(tof_frame_dt, "CSI2 frame data type (0x2a RAW8 / 0x2b RAW10 / 0x2c RAW12)");
static int tof_csi_rate = 500;
static struct sensor_win_size sensor_win_sizes[];	/* fwd: param setter */
static int param_set_csi_rate(const char *val, const struct kernel_param *kp)
{
	int ret = param_set_int(val, kp);
	if (ret == 0 && tof_csi_rate > 0)
		sensor_win_sizes[0].mipi_bps = tof_csi_rate * 1000 * 1000;
	return ret;
}
static const struct kernel_param_ops param_ops_csi_rate = {
	.set = param_set_csi_rate, .get = param_get_int,
};
module_param_cb(csi_rate, &param_ops_csi_rate, &tof_csi_rate, 0644);
MODULE_PARM_DESC(csi_rate, "CSI2 lane rate Mbps, default 500 (register takes Hz; 200-1000 legal)");

/* set when patch+BOOT+NVM completed since the last XSHUT cycle */
static bool tof_booted;

/* NVM calibration mirror (ST Readme: depth decoding needs it as the
 * vl53l9.eeprom calib file for the IPP). Kept after every boot for
 * userspace download via /sys/module/vl53l9_mipi/... or debug tooling. */
u8 tof_nvm_mirror[VL53L9_NVM_DATA_SIZE];
bool tof_nvm_valid;
EXPORT_SYMBOL_GPL(tof_nvm_mirror);
EXPORT_SYMBOL_GPL(tof_nvm_valid);

/* ------------------------------------------------------------------ */
/* I2C layer: 16-bit BE register address + LE payload (ST protocol).
 * Raw i2c_transfer on the subdev's client — the cci helpers only do
 * fixed-width accesses, this chip mixes 8/16/32-bit LE registers.	 */

static struct i2c_client *vl_client(struct v4l2_subdev *sd)
{
	return v4l2_get_subdevdata(sd);
}

static int vl_write_l(struct v4l2_subdev *sd, u16 reg, size_t len,
		      const u8 *data)
{
	struct i2c_client *client = vl_client(sd);
	struct i2c_msg msg;
	u8 buf[VL53L9_I2C_CHUNK_MAX + 2];
	int ret;

	if (len > VL53L9_I2C_CHUNK_MAX || !client)
		return -EINVAL;

	buf[0] = reg >> 8;
	buf[1] = reg & 0xff;
	memcpy(buf + 2, data, len);

	msg.addr = client->addr;
	msg.flags = client->flags;
	msg.buf = buf;
	msg.len = len + 2;

	ret = i2c_transfer(client->adapter, &msg, 1);
	if (ret < 0) {
		sensor_dbg("i2c write reg %04x len %zu => %d\n", reg, len, ret);
		return ret;
	}
	return 0;
}

static int vl_write_array(struct v4l2_subdev *sd, u16 reg, size_t len,
			  const u8 *array)
{
	size_t chunk;
	int ret;

	while (len) {
		chunk = min_t(size_t, len, VL53L9_I2C_CHUNK_MAX);
		ret = vl_write_l(sd, reg, chunk, array);
		if (ret)
			return ret;
		len -= chunk;
		reg += chunk;
		array += chunk;
	}
	return 0;
}

static int vl_read_l(struct v4l2_subdev *sd, u16 reg, size_t len, u8 *val)
{
	struct i2c_client *client = vl_client(sd);
	struct i2c_msg msg[2];
	u8 buf[2];
	int ret;

	/* Block reads (NVM mirror) chunk at the I2C protocol max; the
	 * patch-write path already moves 64-byte blocks over this bus. */
	if (len > VL53L9_I2C_CHUNK_MAX || !client)
		return -EINVAL;

	buf[0] = reg >> 8;
	buf[1] = reg & 0xff;

	msg[0].addr = client->addr;
	msg[0].flags = client->flags;
	msg[0].buf = buf;
	msg[0].len = sizeof(buf);
	msg[1].addr = client->addr;
	msg[1].flags = client->flags | I2C_M_RD;
	msg[1].buf = val;
	msg[1].len = len;

	ret = i2c_transfer(client->adapter, msg, 2);
	if (ret < 0) {
		sensor_dbg("i2c read reg %04x len %zu => %d\n", reg, len, ret);
		return ret;
	}
	return 0;
}

static int vl_read_array(struct v4l2_subdev *sd, u16 reg, size_t len, u8 *array)
{
	size_t chunk;
	int ret;

	while (len) {
		chunk = min_t(size_t, len, VL53L9_I2C_CHUNK_MAX);
		ret = vl_read_l(sd, reg, chunk, array);
		if (ret)
			return ret;
		len -= chunk;
		reg += chunk;
		array += chunk;
	}
	return 0;
}

static int vl_wr8(struct v4l2_subdev *sd, u16 reg, u8 val)
{
	return vl_write_l(sd, reg, 1, &val);
}

static int vl_wr16(struct v4l2_subdev *sd, u16 reg, u16 val)
{
	u8 buf[2];

	put_unaligned_le16(val, buf);
	return vl_write_l(sd, reg, 2, buf);
}

static int vl_wr32(struct v4l2_subdev *sd, u16 reg, u32 val)
{
	u8 buf[4];

	put_unaligned_le32(val, buf);
	return vl_write_l(sd, reg, 4, buf);
}

static int vl_rd8(struct v4l2_subdev *sd, u16 reg, u8 *val)
{
	return vl_read_l(sd, reg, 1, val);
}

static int vl_rd16(struct v4l2_subdev *sd, u16 reg, u16 *val)
{
	u8 buf[2];
	int ret;

	ret = vl_read_l(sd, reg, 2, buf);
	if (!ret)
		*val = get_unaligned_le16(buf);
	return ret;
}

static int vl_rd32(struct v4l2_subdev *sd, u16 reg, u32 *val)
{
	u8 buf[4];
	int ret;

	ret = vl_read_l(sd, reg, 4, buf);
	if (!ret)
		*val = get_unaligned_le32(buf);
	return ret;
}

/* Poll an N-byte register until it equals @expected (LE compare). */
static int vl_poll_reg(struct v4l2_subdev *sd, u16 reg, u32 expected,
		       int nbytes, unsigned long timeout_ms,
		       unsigned int sleep_ms, u32 *last)
{
	unsigned long timeout = jiffies + msecs_to_jiffies(timeout_ms);
	u32 val = 0;
	u8 buf[4];
	int ret;

	for (;;) {
		memset(buf, 0, sizeof(buf));
		ret = vl_read_l(sd, reg, nbytes, buf);
		val = buf[0];
		if (nbytes >= 2)
			val |= buf[1] << 8;
		if (nbytes == 4)
			val |= (buf[2] << 16) | (buf[3] << 24);
		if (!ret && val == expected) {
			if (last)
				*last = val;
			return 0;
		}
		if (time_after(jiffies, timeout)) {
			if (last)
				*last = val;
			return -ETIMEDOUT;
		}
		if (sleep_ms)
			usleep_range(sleep_ms * 1000,
				     (sleep_ms + 1) * 1000);
	}
}

/* ------------------------------------------------------------------ */
/* Protocol ops (ST vl53l9-0.15 logic)					*/

static int vl_run_command(struct v4l2_subdev *sd, u8 cmd,
			  unsigned long timeout_ms, unsigned int sleep_ms)
{
	u8 err = 0;
	u32 cur = 0xffffffff;
	int ret;

	ret = vl_wr8(sd, VL53L9_REGADDR_COMMAND, cmd);
	if (ret)
		return ret;

	ret = vl_poll_reg(sd, VL53L9_REGADDR_COMMAND, VL53L9_COMMAND_NONE, 1,
			  timeout_ms, sleep_ms, &cur);
	if (ret) {
		sensor_err("cmd %02x status %02x (want 00)\n", cmd, (u8)cur);
		vl_rd8(sd, VL53L9_REGADDR_COMMAND_ERROR, &err);
		sensor_err("command error: %02x\n", err);
		return -EBUSY;
	}
	return 0;
}

static int vl_read_error(struct v4l2_subdev *sd)
{
	u8 status = 0;
	u16 code = 0;

	if (vl_rd8(sd, VL53L9_REGADDR_ERROR_STATUS, &status))
		return -EIO;
	if (!status)
		return 0;
	if (status & VL53L9_REGFIELD_FW_ERROR) {
		vl_rd16(sd, VL53L9_REGADDR_ERROR_CODE, &code);
		sensor_err("vl53l9 firmware error: %04x\n", code);
	}
	if (status & VL53L9_REGFIELD_PLL_LOCK_ERROR)
		sensor_err("vl53l9 PLL lock error\n");
	return status;
}

static int vl_patch(struct v4l2_subdev *sd)
{
	int ret;

	ret = vl_write_array(sd, VL53L9_REGADDR_FWPATCH,
			     sizeof(patch_array), patch_array);
	if (ret) {
		sensor_err("fw patch write failed (%d bytes)\n",
			   (int)sizeof(patch_array));
		return ret;
	}
	return vl_wr8(sd, VL53L9_REGADDR_SETTING_INSTALL_PATCH, 1);
}

static int vl_config_csi(struct v4l2_subdev *sd)
{
	u8 isl = 0;
	int ret;

	ret = vl_wr8(sd, VL53L9_REGADDR_CSI2_VIRTUAL_CHANNEL, 0);
	if (ret)
		return ret;
	ret = vl_rd8(sd, VL53L9_REGADDR_CSI2_ISL, &isl);
	if (ret)
		return ret;
	/* ST writes DT=RAW8 into the ISL field — leaving it cleared to 0
	 * (a reserved value) wedges the firmware at frame assembly once
	 * START_STREAM begins: the chip dies off-bus within seconds
	 * (bench 2026-11-02, twice reproduced). */
	isl &= ~VL53L9_REGFIELD_CSI2_ISL_DATA_TYPE;
	isl |= tof_frame_dt & 0x3f; /* ISL dt matches frame dt; 0 would
					 * wedge the fw at frame assembly
					 * (bench 2026-11-02) */
	isl &= ~VL53L9_REGFIELD_CSI2_ISL_FORCE_WIDTH;
	ret = vl_wr8(sd, VL53L9_REGADDR_CSI2_ISL, isl);
	if (ret)
		return ret;
	/* Frame data type: datasheet §5.2 lets the host ADAPT the CSI-2
	 * data types. RAW8 (0x2a) never delivered frames on the V881 —
	 * trying RAW12 (0x2c) to match the bit-width of the proven
	 * OPN8008 recipe (2-lane RAW12 streams fine on this die).
	 * Module param tof_frame_dt selects at load time. */
	ret = vl_wr8(sd, VL53L9_REGADDR_CSI2_FRAME_DATA_TYPE, tof_frame_dt);
	if (ret)
		return ret;
	/* Lane rate gear. UNIT IS HZ, not Mbps: the ST driver writes
	 * link_freqs[0] * 2 = 1000000000 for its 500 MHz overlay, so the
	 * 2026-11-03 sweeps in Mbps (1000/600/400/200) were a million
	 * times too small — firmware ignored them and the PHY counter
	 * never moved. Param stays in Mbps for convenience; x1e6 here. */
	ret = vl_wr32(sd, VL53L9_REGADDR_CSI2_DATA_RATE,
		      tof_csi_rate * 1000 * 1000);
	if (ret)
		return ret;
	{
		u32 rb = 0;

		vl_rd32(sd, VL53L9_REGADDR_CSI2_DATA_RATE, &rb);
		sensor_print("csi rate %d Mbps -> reg 0x%08x readback 0x%08x (%s)\n",
			     tof_csi_rate, tof_csi_rate * 1000 * 1000, rb,
			     rb == tof_csi_rate * 1000 * 1000 ? "ok" : "MISMATCH");
	}
	return vl_wr16(sd, VL53L9_REGADDR_RANGING_FREQ, tof_rang_freq);
}

static int vl_config_dss(struct v4l2_subdev *sd)
{
	int ret;

	ret = vl_wr32(sd, VL53L9_REGADDR_DSS_OR_TREE_LIMIT(VL53L9_CONTEXT_LONG),
		      656);
	if (ret)
		return ret;
	ret = vl_wr8(sd, VL53L9_REGADDR_DSS_AMB_WEIGHT(VL53L9_CONTEXT_LONG),
		     12);
	if (ret)
		return ret;
	ret = vl_wr32(sd, VL53L9_REGADDR_DSS_OR_TREE_LIMIT(VL53L9_CONTEXT_SHORT),
		      656);
	if (ret)
		return ret;
	return vl_wr8(sd, VL53L9_REGADDR_DSS_AMB_WEIGHT(VL53L9_CONTEXT_SHORT),
		     12);
}

static int vl_config_switchover(struct v4l2_subdev *sd)
{
	int ret;

	ret = vl_wr8(sd, VL53L9_REGADDR_RTN_SHORT_OFFSET(VL53L9_CONTEXT_LONG),
		     2);
	if (ret)
		return ret;
	ret = vl_wr16(sd, VL53L9_REGADDR_SWITCHOVER_DIST(VL53L9_CONTEXT_LONG),
		      650);
	if (ret)
		return ret;
	return vl_wr16(sd,
		       VL53L9_REGADDR_SWITCHOVER_DIST(VL53L9_CONTEXT_SHORT),
		       325);
}

static int vl_init_shot_ratios(u16 ratios[static VL53L9_STEP_NUM_MAX],
			       const struct vl53l9_usecase *uc)
{
	ratios[0] = 100;
	if (uc->mode == VL53L9_MODE_INTENSITY)
		return 0;
	ratios[1] = 200;
	if (uc->context == VL53L9_CONTEXT_SHORT) {
		ratios[2] = 400;
		ratios[3] = 615;
		ratios[4] = 1231;
		ratios[5] = 1231;
	} else if (uc->context == VL53L9_CONTEXT_LONG) {
		ratios[2] = 308;
		ratios[3] = 615;
		ratios[4] = 0;
		ratios[5] = 615;
	} else {
		return -EINVAL;
	}
	ratios[6] = 100;
	return 0;
}

static int vl_set_exposure(struct v4l2_subdev *sd, u16 exposure_ms)
{
	const struct vl53l9_usecase *uc = &vl53l9_configs[tof_profile];
	u8 shots[VL53L9_STEP_NUM_MAX * 4];
	u16 ratios[VL53L9_STEP_NUM_MAX] = { 0 };
	u32 step_shot, shot_base, blank_sum = 0;
	unsigned int i;

	if (exposure_ms < 1 || exposure_ms > 30)
		return -EINVAL;
	if (vl_init_shot_ratios(ratios, uc))
		return -EINVAL;

	for (i = 0; i < VL53L9_STEP_NUM_MAX; i++)
		blank_sum += (64 + uc->step_cfg.blanking[i]) * ratios[i];

	shot_base = (500000UL * exposure_ms) / blank_sum;
	memset(shots, 0, sizeof(shots));
	for (i = 0; i < VL53L9_STEP_NUM_MAX; i++) {
		if (uc->mode == VL53L9_MODE_INTENSITY && i)
			break;
		step_shot = shot_base * ratios[i];
		put_unaligned_le32(step_shot & GENMASK(23, 0),
				   &shots[i * 4]);
	}
	return vl_write_array(sd,
			      VL53L9_REGADDR_NB_SHOT_STEP(1, uc->context),
			      sizeof(shots), shots);
}

static int vl_init_crop(struct v4l2_subdev *sd,
			const struct vl53l9_crop_param *param)
{
	u32 crop;
	int ret;

	ret = vl_rd32(sd, VL53L9_REGADDR_CROP_PARAMS, &crop);
	if (ret)
		return ret;
	if (param->enable) {
		crop |= VL53L9_REGFIELD_CROP_ENABLE;
		crop &= ~VL53L9_REGFIELD_CROP_X_SIZE;
		crop |= FIELD_PREP(VL53L9_REGFIELD_CROP_X_SIZE, param->x_size);
		crop &= ~VL53L9_REGFIELD_CROP_Y_SIZE;
		crop |= FIELD_PREP(VL53L9_REGFIELD_CROP_Y_SIZE, param->y_size);
		crop &= ~VL53L9_REGFIELD_CROP_X_OFFSET;
		crop |= FIELD_PREP(VL53L9_REGFIELD_CROP_X_OFFSET,
				   param->x_offset);
		crop &= ~VL53L9_REGFIELD_CROP_Y_OFFSET;
		crop |= FIELD_PREP(VL53L9_REGFIELD_CROP_Y_OFFSET,
				   param->y_offset);
	} else {
		crop &= ~VL53L9_REGFIELD_CROP_ENABLE;
	}
	return vl_wr32(sd, VL53L9_REGADDR_CROP_PARAMS, crop);
}

static int vl_init_illumination(struct v4l2_subdev *sd, bool enable)
{
	u32 pad;
	int ret;

	ret = vl_rd32(sd, VL53L9_REGADDR_CAB_LDD_PAD_CTRL, &pad);
	if (ret)
		return ret;
	ret = vl_wr8(sd, VL53L9_REGADDR_LDD_FW_BYPASS, enable ? 0 : 1);
	if (ret)
		return ret;
	pad &= ~VL53L9_REGFIELD_CAB_APC_GATE_EN;
	pad |= FIELD_PREP(VL53L9_REGFIELD_CAB_APC_GATE_EN, enable ? 1 : 0);
	return vl_wr32(sd, VL53L9_REGADDR_CAB_LDD_PAD_CTRL, pad);
}

/* Ranging profiles drive the VCSEL (active illumination); the ambient
 * attenuation scales with context (ST vl53l9_init_intensity). */
static int vl_init_intensity(struct v4l2_subdev *sd, u8 ctx)
{
	const struct vl53l9_usecase *uc = &vl53l9_configs[tof_profile];
	u32 algo;
	int ret;

	ret = vl_init_illumination(sd, true);
	if (ret)
		return ret;
	ret = vl_wr8(sd, VL53L9_REGADDR_STEP_NUMBER(ctx), 7);
	if (ret)
		return ret;
	ret = vl_wr8(sd, VL53L9_REGADDR_STEP_NUMBER(VL53L9_CONTEXT_LONG), 6);
	if (ret)
		return ret;
	ret = vl_rd32(sd, VL53L9_REGADDR_CAB_ALGO_SCALE, &algo);
	if (ret)
		return ret;
	algo &= ~VL53L9_REGFIELD_CAB_AMBIENT_ATTENUATION;
	algo |= FIELD_PREP(VL53L9_REGFIELD_CAB_AMBIENT_ATTENUATION, 4);
	return vl_wr32(sd, VL53L9_REGADDR_CAB_ALGO_SCALE, algo);
}

static int vl_set_profile(struct v4l2_subdev *sd)
{
	const struct vl53l9_usecase *uc = &vl53l9_configs[tof_profile];
	struct sensor_info *info = to_state(sd);
	u32 dist_scalers = 0;
	u16 height;
	u8 ctx;
	int ret;

	height = info->height - VL53L9_STATUS_LINES_NB;
	ctx = uc->context;

	ret = vl_wr8(sd, VL53L9_REGADDR_MODE, uc->mode);
	if (ret)
		return ret;
	ret = vl_wr8(sd, VL53L9_REGADDR_SYNCHRO, VL53L9_SYNCHRO_AUTONOMOUS);
	if (ret)
		return ret;
	ret = vl_wr8(sd, VL53L9_REGADDR_POWER_MODE, uc->power);
	if (ret)
		return ret;
	ret = vl_init_crop(sd, &uc->crop_param);
	if (ret)
		return ret;
	ret = vl_wr8(sd, VL53L9_REGADDR_FORMAT, uc->format);
	if (ret)
		return ret;
	/* Frame period: ST writes it in set_profile; without it the fw
	 * runs its default period and streams ~1 frame every 4 seconds
	 * (board-measured 0.24 fps, 2026-11-03). */
	ret = vl_wr32(sd, VL53L9_REGADDR_FRAME_PERIOD,
		      tof_frame_period ? tof_frame_period : uc->frame_period_us);
	if (!ret)
		sensor_print("frame period %d us\n",
			     tof_frame_period ? tof_frame_period
					      : uc->frame_period_us);
	if (ret)
		return ret;
	ret = vl_wr16(sd, VL53L9_REGADDR_CSI2_FRAME_WIDTH, info->width);
	if (ret)
		return ret;
	ret = vl_wr16(sd, VL53L9_REGADDR_CSI2_FRAME_HEIGHT, height);
	if (ret)
		return ret;
	ret = vl_wr8(sd, VL53L9_REGADDR_FRAME_SIG_MODE,
		     VL53L9_FRAME_SIG_MODE_INTR_PAD);
	if (ret)
		return ret;
	ret = vl_wr8(sd, VL53L9_REGADDR_INTR_OUTPUT_MODE,
		     VL53L9_INTR_PAD_MODE_CMOS);
	if (ret)
		return ret;
	ret = vl_wr32(sd, VL53L9_REGADDR_FRAME_PERIOD,
		      tof_frame_period ? tof_frame_period : uc->frame_period_us);
	if (!ret)
		sensor_print("frame period %d us\n",
			     tof_frame_period ? tof_frame_period
					      : uc->frame_period_us);
	if (ret)
		return ret;
	ret = vl_wr8(sd, VL53L9_REGADDR_OUTPUT_IF, VL53L9_OUTPUT_IF_CSI2);
	if (ret)
		return ret;
	ret = vl_wr8(sd, VL53L9_REGADDR_CONTEXT_SELECTION, ctx);
	if (ret)
		return ret;
	ret = vl_wr16(sd, VL53L9_REGADDR_CAL_PROG_OFFSET_1TO5,
		      (u16)uc->cal_prog_offset_1_5);
	if (ret)
		return ret;
	ret = vl_wr16(sd, VL53L9_REGADDR_CAL_PROG_OFFSET_6,
		      (u16)uc->cal_prog_offset_6);
	if (ret)
		return ret;
	ret = vl_wr8(sd, VL53L9_REGADDR_BINNING(ctx), uc->binning);
	if (ret)
		return ret;
	ret = vl_wr8(sd, VL53L9_REGADDR_DSS_MODE(ctx), uc->dss_mode);
	if (ret)
		return ret;
	ret = vl_wr8(sd, VL53L9_REGADDR_REPEAT(ctx), 1);
	if (ret)
		return ret;
	ret = vl_write_array(sd, VL53L9_REGADDR_VCSEL_CH0_STEP(1, ctx),
			     sizeof(uc->step_cfg.channel_0),
			     uc->step_cfg.channel_0);
	if (ret)
		return ret;
	ret = vl_write_array(sd, VL53L9_REGADDR_VCSEL_CH1_STEP(1, ctx),
			     sizeof(uc->step_cfg.channel_1),
			     uc->step_cfg.channel_1);
	if (ret)
		return ret;
	ret = vl_write_array(sd, VL53L9_REGADDR_BLANKING_STEP(1, ctx),
			     sizeof(uc->step_cfg.blanking),
			     (const u8 *)uc->step_cfg.blanking);
	if (ret)
		return ret;
	ret = vl_write_array(sd, VL53L9_REGADDR_MAX_DITHERING_STEP(1, ctx),
			     sizeof(uc->step_cfg.dithering),
			     uc->step_cfg.dithering);
	if (ret)
		return ret;
	ret = vl_set_exposure(sd, uc->expo_ms);
	if (ret)
		return ret;
	dist_scalers |= FIELD_PREP(VL53L9_REGFIELD_CAB_SHORT_SCALE,
				   uc->cab_short_dist_scale);
	dist_scalers |= FIELD_PREP(VL53L9_REGFIELD_CAB_LONG_SCALE,
				   uc->cab_long_dist_scale);
	ret = vl_wr32(sd, VL53L9_REGADDR_CAB_DIST_SCALE, dist_scalers);
	if (ret)
		return ret;
	return vl_init_intensity(sd, ctx);
}

static void vl_xshut_cycle(struct v4l2_subdev *sd);

static int vl_boot(struct v4l2_subdev *sd)
{
	/* 2.3 kB NVM mirror — static, not stack (ST keeps it in the heap
	 * device struct; a 2332-byte frame is deep for the 8 kB riscv
	 * kernel stack). Single-instance driver, no reentrancy. */
	static u8 nvm[VL53L9_NVM_DATA_SIZE];
	int ret;
	u32 fsm = 0;

	ret = vl_poll_reg(sd, VL53L9_REGADDR_FSM, VL53L9_FSM_READY_TO_BOOT, 1,
			  VL53L9_TIMEOUT_MS, 1, &fsm);
	if (ret == 0)
		goto boot;

	/* Board reality (bench 2026-10-29): the chip idles in STANDBY
	 * (0x02) with no firmware loaded once the ROM boot window passes —
	 * STANDBY is the fw-less idle state, not "already booted". The
	 * patch+BOOT sequence works from there, so accept it instead of
	 * demanding a fresh READY_TO_BOOT. */
	ret = vl_rd32(sd, VL53L9_REGADDR_FSM, &fsm);
	if (ret == 0 && (fsm & 0xff) == VL53L9_FSM_STANDBY) {
		sensor_print("boot from STANDBY (fw-less idle)\n");
		goto boot;
	}

	/* Anything else: hard-reset via XSHUT and retry the boot window. */
	sensor_err("FSM=%02x not bootable, XSHUT re-cycle\n", (u8)fsm);
	vl_xshut_cycle(sd);
	ret = vl_poll_reg(sd, VL53L9_REGADDR_FSM, VL53L9_FSM_READY_TO_BOOT, 1,
			  VL53L9_TIMEOUT_MS, 1, &fsm);
	if (ret) {
		sensor_err("expected READY_TO_BOOT, FSM=%02x\n", (u8)fsm);
		return -EIO;
	}
boot:

	ret = vl_patch(sd);
	if (ret) {
		sensor_err("sensor patch failed %d\n", ret);
		return ret;
	}

	ret = vl_run_command(sd, VL53L9_COMMAND_BOOT, VL53L9_LONG_TIMEOUT_MS,
			     20);
	if (ret) {
		sensor_err("cmd boot failed %d\n", ret);
		return ret;
	}

	ret = vl_poll_reg(sd, VL53L9_REGADDR_FSM, VL53L9_FSM_STANDBY, 1,
			  VL53L9_TIMEOUT_MS, 1, &fsm);
	if (ret) {
		sensor_err("expected STANDBY after boot, FSM=%02x\n", (u8)fsm);
		return -EIO;
	}

	/* NVM/calibration mirror (ST reads it for the NVM_DATA control;
	 * kept to validate the bus can pull 2.3kB back to back) */
	ret = vl_read_array(sd, VL53L9_REGBASE_DEBUG_SETTINGS,
			    sizeof(nvm), nvm);
	if (ret) {
		sensor_err("calib data read failed %d\n", ret);
		return ret;
	}
	memcpy(tof_nvm_mirror, nvm, sizeof(tof_nvm_mirror));
	tof_nvm_valid = true;

	ret = vl_config_switchover(sd);
	if (ret)
		return ret;
	ret = vl_config_csi(sd);
	if (ret)
		return ret;
	ret = vl_config_dss(sd);
	if (ret)
		return ret;

	tof_booted = true;
	sensor_print("vl53l9 booted (patch rev %d.%d, NVM %zu bytes ok)\n",
		     VL53L9_FWPATCH_REVISION_MAJOR,
		     VL53L9_FWPATCH_REVISION_MINOR, sizeof(nvm));
	return 0;
}

static int vl_detect(struct v4l2_subdev *sd)
{
	u32 id = 0;
	u16 rom = 0;
	int ret;

	ret = vl_poll_reg(sd, VL53L9_REGADDR_MODEL_ID, VL53L9_MODEL_ID, 4,
			  VL53L9_TIMEOUT_MS, 1, &id);
	if (ret) {
		sensor_err("unsupported sensor id %08x\n", id);
		return -ENODEV;
	}
	ret = vl_rd16(sd, VL53L9_REGADDR_ROM_REVISION, &rom);
	if (ret)
		return ret;
	if (rom < VL53L9_ROM_REVISION) {
		sensor_err("unsupported ROM revision %04x\n", rom);
		return -ENODEV;
	}
	sensor_print("vl53l9 detected: id %08x rom %04x\n", id, rom);
	return 0;
}

/* ------------------------------------------------------------------ */
/* VIN framework glue							*/

/*
 * XSHUT hard reset: bench 2026-11-02 proved XSHUT is driven from PH6
 * (LOW = held in reset — a stream-wedged chip whose I2C read-probe
 * still ACKs revives on this cycle; PH6 left LOW at probe time keeps
 * a fresh chip dead, both directions observed). os_gpio_write is the
 * legacy integer API: values are PHYSICAL levels, the DT polarity
 * flag is ignored. End HIGH = released = chip runs.
 */
static void vl_xshut_cycle(struct v4l2_subdev *sd)
{
	vin_gpio_write(sd, RESET, CSI_GPIO_LOW);	/* assert reset */
	usleep_range(5000, 10000);
	vin_gpio_write(sd, RESET, CSI_GPIO_HIGH);	/* release */
	usleep_range(40000, 100000);
}

static int sensor_power(struct v4l2_subdev *sd, int on)
{
	switch (on) {
	case PWR_ON:
		sensor_dbg("PWR_ON\n");
		/* TMUX646: OE/ (PL0, VSYNC slot) LOW enables the mux,
		 * SEL (PD6, MIPI_SW slot) HIGH routes Port B = TOF.
		 * Re-arm pin ownership first (PWR_OFF releases). */
		vin_gpio_set_status(sd, VSYNC, 1);
		vin_gpio_set_status(sd, MIPI_SW, 1);
		vin_gpio_set_status(sd, RESET, 1);
		vin_gpio_write(sd, VSYNC, CSI_GPIO_LOW);
		vin_gpio_write(sd, MIPI_SW, CSI_GPIO_HIGH);
		/* MCLK BEFORE XSHUT release: set the rate first, enabling
		 * after re-dividing glitches EXTCLK while the chip boots
		 * (sc1220iot bench 2026-09-22 lesson). */
		vin_set_mclk_freq(sd, TOF_MCLK);
		usleep_range(1000, 1635);
		vin_set_mclk(sd, ON);
		usleep_range(10000, 16350);
		vl_xshut_cycle(sd);
		tof_booted = false;
		break;
	case PWR_OFF:
		sensor_dbg("PWR_OFF\n");
		vin_set_mclk(sd, OFF);
		/* keep XSHUT released and the mux enabled — the chip sits
		 * in STANDBY and the seat stays selected; a later PWR_ON
		 * XSHUT-cycles anyway */
		vin_gpio_set_status(sd, RESET, 0);
		break;
	case STBY_ON:
	case STBY_OFF:
		/* soft standby via STOP/START stream commands only */
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static int sensor_detect(struct v4l2_subdev *sd)
{
	int ret;

	ret = vl_detect(sd);
	if (ret)
		sensor_err("chip found is not a VL53L9 or I2C dead\n");
	return ret;
}

static int sensor_init(struct v4l2_subdev *sd, u32 val)
{
	struct sensor_info *info = to_state(sd);

	sensor_dbg("sensor_init\n");

	if (sensor_detect(sd))
		return -ENODEV;

	info->focus_status = 0;
	info->low_speed = 0;
	info->width = 100;
	/* ST mode height: 149 lines = 148 image + 1 status line. The CSI
	 * frame height written to the fw is height - 1 (image lines only);
	 * with 148 here the fw got 147 and rejected START_STREAM with
	 * firmware error 0006 (geometry check). The V4L2 win stays 148 —
	 * that is what the V881 parser counts. */
	info->height = 149;
	info->hflip = 0;
	info->vflip = 0;
	info->gain = 0;
	info->exp = 0;
	info->tpf.numerator = 1;
	info->tpf.denominator = 30;

	return 0;
}

static int sensor_get_fmt_mbus_core(struct v4l2_subdev *sd, int *code)
{
	struct sensor_info *info = to_state(sd);

	*code = info->fmt->mbus_code;
	return 0;
}

/* defined below the win/format tables (sc1220iot keeps them there too) */
static int sensor_s_exp_gain(struct v4l2_subdev *sd,
			     struct sensor_exp_gain *exp_gain);
static int sensor_s_fps(struct v4l2_subdev *sd, struct sensor_fps *fps);

static long sensor_ioctl(struct v4l2_subdev *sd, unsigned int cmd, void *arg)
{
	struct sensor_info *info = to_state(sd);

	switch (cmd) {
	case GET_CURRENT_WIN_CFG:
		if (info->current_wins != NULL) {
			memcpy(arg, info->current_wins,
			       sizeof(*info->current_wins));
			return 0;
		}
		sensor_err("empty wins!\n");
		return -1;
	case SET_FPS:
		return 0;	/* TOF frame period rides the profile */
	case VIDIOC_VIN_SENSOR_EXP_GAIN:
		return sensor_s_exp_gain(sd, (struct sensor_exp_gain *)arg);
	case VIDIOC_VIN_SENSOR_SET_FPS:
		return sensor_s_fps(sd, (struct sensor_fps *)arg);
	case VIDIOC_VIN_SENSOR_CFG_REQ:
		sensor_cfg_req(sd, (struct sensor_config *)arg);
		return 0;
	case VIDIOC_VIN_GET_SENSOR_CODE:
		sensor_get_fmt_mbus_core(sd, (int *)arg);
		return 0;
	default:
		return -EINVAL;
	}
}

/*
 * Mono GREY payload. The V881 MIPI table maps the RAW media-bus codes
 * to their MIPI DT widths, so the Bayer-flavoured codes are the
 * on-ramp; the data is plain depth/intensity samples. Entry 0 pairs
 * with tof_frame_dt 0x2c (RAW12 container, what the fw emits today on
 * this rail), entry 1 with the sensor-native RAW8 byte stream
 * (0x2a) — VIN only assembles frames when the advertised bus width
 * matches the wire DT (RAW8 wire + 12-bit table = parser rows count,
 * frame cnt stays 0, bench 2026-11-03). Probe picks by param.
 */
static struct sensor_format_struct sensor_formats[] = {
	{
		.desc = "RAW12 GREY (TOF, dt 0x2c)",
		.mbus_code = MEDIA_BUS_FMT_SBGGR12_1X12,
		.regs = NULL,
		.regs_size = 0,
		.bpp = 1
	},
	{
		.desc = "RAW8 GREY (TOF native, dt 0x2a)",
		.mbus_code = MEDIA_BUS_FMT_SBGGR8_1X8,
		.regs = NULL,
		.regs_size = 0,
		.bpp = 1
	},
};
#define N_FMTS ARRAY_SIZE(sensor_formats)
#define FMT_IDX_RAW8	1

/*
 * Single 100x148 ranging window. ST's v4l2 mode is 100x149 with the
 * sensor programmed to CSI height 148 (149 - 1 status line); the V881
 * parser counts programmed image lines, so the win is 148 — bump if
 * the DMA reports a short last line on the board.
 * hts/vts/pclk are nominal (frame-completion timeouts only; timing
 * lives in the sensor's frame-period register).
 */
static struct sensor_win_size sensor_win_sizes[] = {
	{
		.width = 100,
		.height = 148,	/* 160 (16-aligned) tested — no change
				 * (0.56 fps, bkbuf still 144 rows),
				 * height alignment is not the throttle */
		.hoffset = 0,
		.voffset = 0,
		.hts = 100,
		.vts = 148,
		.pclk = 100 * 148 * 30,
		.mipi_bps = 500 * 1000 * 1000, /* production default 500 Mbps (ST FAE
						* suggestion, 200M-1G legal); runtime-tunable
						* via csi_rate param */
		/* Clocks copied from the camera2-proven win (bench 2026-11-02:
		 * the 300M/300M values left ISP_CLK at 0 and the parser->ISP
		 * bridge never moved data; 432M is a legal ISP-tree gear). */
		.top_clk = 900000000,
		.isp_clk = 432000000,
		.fps_fixed = 30,
		.bin_factor = 1,
		.intg_min = 1 << 4,
		.intg_max = 30 << 4,
		.gain_min = 1 << 4,
		.gain_max = 1 << 4,
		.regs = NULL,
		.regs_size = 0,
		.set_size = NULL,
	},
};
#define N_WIN_SIZES (ARRAY_SIZE(sensor_win_sizes))

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 1, 0)
static int sensor_g_mbus_config(struct v4l2_subdev *sd, unsigned int pad,
				struct v4l2_mbus_config *cfg)
{
	cfg->type = V4L2_MBUS_CSI2_DPHY;
	cfg->bus.mipi_csi2.num_data_lanes = 0 | V4L2_MBUS_CSI2_1_LANE |
		V4L2_MBUS_CSI2_CHANNEL_0;
	return 0;
}
#else
static int sensor_g_mbus_config(struct v4l2_subdev *sd,
				struct v4l2_mbus_config *cfg)
{
	cfg->type = V4L2_MBUS_CSI2_DPHY;
	cfg->flags = 0 | V4L2_MBUS_CSI2_1_LANE | V4L2_MBUS_CSI2_CHANNEL_0;
	return 0;
}
#endif

/* The ISP has no exposure/gain loop to serve here (illumination rides
 * the profile); stubs keep the control handler and ISP hooks happy. */
static int sensor_s_exp(struct v4l2_subdev *sd, int value, int ae_flag)
{
	return 0;
}

static int sensor_g_exp(struct v4l2_subdev *sd, int *value)
{
	*value = vl53l9_configs[tof_profile].expo_ms << 4;
	return 0;
}

static int sensor_s_gain(struct v4l2_subdev *sd, int value)
{
	return 0;
}

static int sensor_g_gain(struct v4l2_subdev *sd, int *value)
{
	*value = 1 << 4;
	return 0;
}

static int sensor_s_exp_gain(struct v4l2_subdev *sd,
			     struct sensor_exp_gain *exp_gain)
{
	return 0;
}

static int sensor_s_fps(struct v4l2_subdev *sd, struct sensor_fps *fps)
{
	return 0;
}

static int sensor_s_stream(struct v4l2_subdev *sd, int enable)
{
	struct sensor_info *info = to_state(sd);
	int ret;
	u32 fsm = 0;

	if (!enable) {
		ret = vl_run_command(sd, VL53L9_COMMAND_STOP_STREAM,
				     VL53L9_LONG_TIMEOUT_MS, 20);
		if (ret)
			sensor_err("cmd stop stream failed %d\n", ret);
		ret = vl_poll_reg(sd, VL53L9_REGADDR_FSM, VL53L9_FSM_STANDBY, 1,
				  1000, 20, &fsm);
		/* Best-effort: a wedged stop must not poison the pipeline
		 * (the next probe then reads id 0x0 while the chip still
		 * streams and everything cascades — bench 2026-10-29). The
		 * next PWR_ON MCLK cycle reboots the chip anyway. */
		if (ret)
			sensor_err("stop: FSM=%02x after 1s (continuing)\n",
				   (u8)fsm);
		else
			sensor_print("vl53l9: stream off (FSM standby)\n");
		return 0;
	}

	sensor_dbg("s_stream on: %dx%d profile %d\n", info->width,
		   info->height, tof_profile);

	if (!tof_booted) {
		ret = vl_boot(sd);
		if (ret)
			return ret;
	}

	ret = vl_set_profile(sd);
	if (ret) {
		sensor_err("profile set failed %d\n", ret);
		vl_read_error(sd);
		return ret;
	}

	/* Re-apply the CSI block every stream-on: the standby-settings
	 * registers only take effect while the chip idles in STANDBY, and
	 * re-writing lets the csi_rate module param retune the lane rate
	 * without a full re-boot cycle (bench 2026-11-02). */
	ret = vl_config_csi(sd);
	if (ret) {
		sensor_err("csi reconfig failed %d\n", ret);
		return ret;
	}

	ret = vl_run_command(sd, VL53L9_COMMAND_START_STREAM,
			     VL53L9_LONG_TIMEOUT_MS, 20);
	if (ret) {
		sensor_err("cmd start stream failed %d\n", ret);
		return ret;
	}

	ret = vl_poll_reg(sd, VL53L9_REGADDR_FSM, VL53L9_FSM_STREAMING, 1,
			  VL53L9_TIMEOUT_MS, 1, &fsm);
	if (ret) {
		sensor_err("expected STREAMING, FSM=%02x\n", (u8)fsm);
		vl_read_error(sd);
		return -EIO;
	}

	sensor_print("vl53l9: stream on (FSM streaming, RAW8 %dx%d @30)\n",
		     info->width, info->height);
	return 0;
}

/* ------------------------------------------------------------------- */

static int sensor_g_ctrl(struct v4l2_ctrl *ctrl)
{
	struct sensor_info *info =
		container_of(ctrl->handler, struct sensor_info, handler);
	struct v4l2_subdev *sd = &info->sd;

	switch (ctrl->id) {
	case V4L2_CID_GAIN:
		return sensor_g_gain(sd, &ctrl->val);
	case V4L2_CID_EXPOSURE:
		return sensor_g_exp(sd, &ctrl->val);
	}
	return -EINVAL;
}

static int sensor_s_ctrl(struct v4l2_ctrl *ctrl)
{
	struct sensor_info *info =
		container_of(ctrl->handler, struct sensor_info, handler);
	struct v4l2_subdev *sd = &info->sd;

	switch (ctrl->id) {
	case V4L2_CID_GAIN:
		return sensor_s_gain(sd, ctrl->val);
	case V4L2_CID_EXPOSURE:
		return sensor_s_exp(sd, ctrl->val, 0);
	}
	return -EINVAL;
}

int sensor_try_ctrl(struct v4l2_ctrl *ctrl)
{
	return 0;
}

static const struct v4l2_ctrl_ops sensor_ctrl_ops = {
	.g_volatile_ctrl = sensor_g_ctrl,
	.s_ctrl = sensor_s_ctrl,
	.try_ctrl = sensor_try_ctrl,
};

static const struct v4l2_subdev_core_ops sensor_core_ops = {
	.init = sensor_init,
	.s_power = sensor_power,
	.ioctl = sensor_ioctl,
#if IS_ENABLED(CONFIG_COMPAT)
	.compat_ioctl32 = sensor_compat_ioctl32,
#endif
};

static const struct v4l2_subdev_video_ops sensor_video_ops = {
	.s_stream = sensor_s_stream,
};

static const struct v4l2_subdev_pad_ops sensor_pad_ops = {
	.enum_mbus_code = sensor_enum_mbus_code,
	.enum_frame_size = sensor_enum_frame_size,
	.enum_frame_interval = sensor_enum_frame_interval,
	.get_fmt = sensor_get_fmt,
	.set_fmt = sensor_set_fmt,
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 10, 0)
	.get_mbus_config = sensor_g_mbus_config,
#endif
};

static const struct v4l2_subdev_ops sensor_ops = {
	.core = &sensor_core_ops,
	.video = &sensor_video_ops,
	.pad = &sensor_pad_ops,
};

static struct cci_driver cci_drv[] = {
	{
		.name = SENSOR_NAME,
		.addr_width = CCI_BITS_16,
		.data_width = CCI_BITS_8,
	}
};

static int sensor_init_controls(struct v4l2_subdev *sd,
				const struct v4l2_ctrl_ops *ops)
{
	struct sensor_info *info = to_state(sd);
	struct v4l2_ctrl_handler *handler = &info->handler;
	struct v4l2_ctrl *ctrl;
	int ret = 0;

	v4l2_ctrl_handler_init(handler, 4);

	ctrl = v4l2_ctrl_new_std(handler, ops, V4L2_CID_GAIN, 1 * 1600,
				 1 * 1600, 1, 1 * 1600);
	if (ctrl != NULL)
		ctrl->flags |= V4L2_CTRL_FLAG_VOLATILE;
	ctrl = v4l2_ctrl_new_std(handler, ops, V4L2_CID_EXPOSURE, 1,
				 30 << 4, 1, 1);
	if (ctrl != NULL)
		ctrl->flags |= V4L2_CTRL_FLAG_VOLATILE;

	if (handler->error) {
		ret = handler->error;
		v4l2_ctrl_handler_free(handler);
	}

	sd->ctrl_handler = handler;

	return ret;
}

static int sensor_dev_id;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 6, 0)
static int sensor_probe(struct i2c_client *client)
#else
static int sensor_probe(struct i2c_client *client,
			const struct i2c_device_id *id)
#endif
{
	struct v4l2_subdev *sd;
	struct sensor_info *info;
	int i;

	info = kzalloc(sizeof(*info), GFP_KERNEL);
	if (info == NULL)
		return -ENOMEM;
	sd = &info->sd;

	if (client) {
		for (i = 0; i < SENSOR_NUM; i++) {
			if (!strcmp(cci_drv[i].name, client->name))
				break;
		}
		cci_dev_probe_helper(sd, client, &sensor_ops, &cci_drv[i]);
	} else {
		cci_dev_probe_helper(sd, client, &sensor_ops,
				     &cci_drv[sensor_dev_id++]);
	}

	sensor_init_controls(sd, &sensor_ctrl_ops);

	mutex_init(&info->lock);

	info->fmt = &sensor_formats[(tof_frame_dt == 0x2a) ? FMT_IDX_RAW8 : 0];
	info->fmt_pt = info->fmt;
	info->win_pt = &sensor_win_sizes[0];
	info->fmt_num = N_FMTS;
	info->win_size_num = N_WIN_SIZES;
	info->sensor_field = V4L2_FIELD_NONE;
	info->combo_mode = CMB_TERMINAL_RES | CMB_PHYA_OFFSET3 | MIPI_NORMAL_MODE;
	info->stream_seq = MIPI_BEFORE_SENSOR;
	info->af_first_flag = 1;
	info->exp = 0;
	info->gain = 0;

	sensor_print("vl53l9_mipi probe (i2c 0x%02x)\n",
		     client ? client->addr : 0);
	return 0;
}

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 1, 0)
static int sensor_remove(struct i2c_client *client)
#else
static void sensor_remove(struct i2c_client *client)
#endif
{
	struct v4l2_subdev *sd;
	int i;

	if (client) {
		for (i = 0; i < SENSOR_NUM; i++) {
			if (!strcmp(cci_drv[i].name, client->name))
				break;
		}
		sd = cci_dev_remove_helper(client, &cci_drv[i]);
	} else {
		sd = cci_dev_remove_helper(client, &cci_drv[sensor_dev_id++]);
	}

	kfree(to_state(sd));
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 1, 0)
	return 0;
#endif
}

static const struct i2c_device_id sensor_id[] = {
	{SENSOR_NAME, 0},
	{}
};

MODULE_DEVICE_TABLE(i2c, sensor_id);

static struct i2c_driver sensor_driver[] = {
	{
		.driver = {
			   .owner = THIS_MODULE,
			   .name = SENSOR_NAME,
			   },
		.probe = sensor_probe,
		.remove = sensor_remove,
		.id_table = sensor_id,
	},
};

static __init int init_sensor(void)
{
	int i, ret = 0;

	sensor_dev_id = 0;

	for (i = 0; i < SENSOR_NUM; i++)
		ret = cci_dev_init_helper(&sensor_driver[i]);

	return ret;
}

static __exit void exit_sensor(void)
{
	int i;

	sensor_dev_id = 0;

	for (i = 0; i < SENSOR_NUM; i++)
		cci_dev_exit_helper(&sensor_driver[i]);
}

VIN_INIT_DRIVERS(init_sensor);
/* Like sc1220iot: register the exit path so rmmod works (the SDK
 * sensor drivers register init only and load permanent). */
module_exit(exit_sensor);
