// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * A V4L2 driver for SmartSens SC1220IOT raw cameras (reGoggles overlay).
 *
 * Probe-first bring-up driver, cloned from the SDK's sc533hai_mipi.c
 * pattern (same SmartSens register family: 16-bit register address,
 * 8-bit data, ID split across 0x3107/0x3108, exposure 0x3e00 family).
 *
 * What works today: power-on sequence (PWDN/XSHUTDN per datasheet
 * section 1.3.1), MCLK 24 MHz via the VIN framework, I2C register
 * access and chip-ID detect (0xd5 0x9e), exposure/gain ladder.
 *
 * Image output: the vendor FAE settings (V1P13_20260227, full-res
 * 4000x3000 linear mode) landed 2026-09-09 and now ride
 * sensor_2000x1500_bin_regs[]. More modes (3264x2248 / binned preview)
 * follow the same pattern: one regval_list + one win_size entry.
 *
 * Hardware notes (EVT1-mod bench board, reGoggles):
 *   - I2C address 7-bit 0x10 on this module (SID-strapped, NOT the
 *     0x36 datasheet default).
 *   - EXTCLK = SoC MCLK 24 MHz (module has no oscillator).
 *   - D-PHY, 2 data lanes max per MIPI port on this board.
 *   - Camera 1 sits on TCA9548A mux channel 2 -> Linux i2c-5.
 */
#include <linux/init.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/i2c.h>
#include <linux/delay.h>
#include <linux/videodev2.h>
#include <linux/clk.h>
#include <media/v4l2-device.h>
#include <media/v4l2-mediabus.h>
#include <linux/io.h>
#include <linux/of.h>

#include "../../utility/vin_log.h"
#include "camera.h"
#include "sensor_helper.h"

MODULE_AUTHOR("reGoggles");
MODULE_DESCRIPTION("A low-level driver for SC1220IOT sensors (probe-first)");
MODULE_LICENSE("GPL");

/*
 * EXTCLK the VIN MCLK pad drives at sensor power-on. The vendor table is
 * characterized at 24 MHz (PLL ref; datasheet 1.7: PLL input 18-64 MHz,
 * FVCO 1000-4000 MHz). Lower values scale ALL PLL outputs linearly with
 * the same register table — bench knob for the lane-rate-vs-CSI-throughput
 * experiment (12M = SDK whitelist integer divide; below datasheet min,
 * empirically OK to try: expect lane rate and fps to scale by mclk/24M).
 */
static uint mclk_hz = 24 * 1000 * 1000;
module_param(mclk_hz, uint, 0644);
MODULE_PARM_DESC(mclk_hz, "sensor EXTCLK in Hz (default 24000000; SDK supports 24M/12M/6M integer paths)");

/* forward: the bench PLL knob is defined with its module_param near
 * bench_pll_patch(); the s_stream verify reads it to check what the
 * table actually programmed (576M profile: 0x0c, was hardcoded 0x1e). */
static unsigned int bench_pll_ea;

/*
 * Ignore ISP/MPP exposure writes and keep the table value. Bench
 * 2026-09-18: the MPP ISP's AEWB stats pipeline errors out
 * ("AEWB: stats error, skipping buffer") with our 2000x1500 LBC
 * config, so its AE loop is BLIND and pins exposure+gain at max
 * (fully-exposed smeared frames). Lock = manual exposure until the
 * stats path is fixed. Live adjust: sc_cmd "w 3e02 <hex>".
 */
static bool exp_lock;
module_param(exp_lock, bool, 0644);
MODULE_PARM_DESC(exp_lock, "ignore ISP exposure writes (manual mode, table value stands)");
static bool fsync_out = true;
module_param(fsync_out, bool, 0644);
MODULE_PARM_DESC(fsync_out, "FSYNC pad as 30Hz XVS output master feeding the IMU DEN (0=pad stays Hi-Z input)");

static bool gain_lock;
module_param(gain_lock, bool, 0644);
MODULE_PARM_DESC(gain_lock, "ignore ISP gain writes (manual mode, table value stands)");

/* Gain ceiling in q4 units (16<<4 = 16x). The fallback effect table's AE
 * ramps gain without bound against this sensor (bench 2026-09-20: +3 q4
 * every 100ms until highlight clipping -> magenta frames). 0 disables. */
static int gain_cap = 16 << 4;
module_param(gain_cap, int, 0644);
MODULE_PARM_DESC(gain_cap, "max total gain the ISP may command, q4 (0=off)");

/* Exposure ceiling in lines. MUST stay below the mode VTS (576M profile: 1686)
 * With a large white area in frame the fallback table's AE oscillates
 * clip<->recover while exposure sits at the ceiling; lowering this caps
 * total light so highlights stop clipping and AE converges (dimmer but
 * stable). Runtime-tunable. */
static int exp_cap = 1518;			/* 3 * 506 lines = 30.00ms (exact 50Hz multiple, < VTS 1686) */
module_param(exp_cap, int, 0644);
MODULE_PARM_DESC(exp_cap, "max exposure lines; keep < VTS(1686) or fps drops (sensor stretches frames)");

static int force_win = -1;
module_param(force_win, int, 0644);
MODULE_PARM_DESC(force_win, "pin the sensor win (0=2000x1500 1=1920x1080 2=1280x720, -1=auto-match request). CAUTION: on sun252 VIPP0 has NO scaler (VIPP_ALL_NOT in sunxi_scaler.c) — a smaller requested size center-CROPS instead of downscaling, so for full-FOV output just select the matching win with force_win=-1.");

#define MCLK              (mclk_hz)
#define V4L2_IDENT_SENSOR 0xd59e

/*
 * The nominal (default) frame rate.
 */
#define SENSOR_FRAME_RATE 30

/*
 * The SC1220IOT i2c address (8-bit write form; the binding address
 * comes from the DT sensorN_twi_addr property). NOTE: the reGoggles
 * bench module is SID-strapped to 7-bit 0x10 (NOT the 0x36 default) —
 * board-verified 2026-09-08: ID 0xd5 0x9e reads back at 0x10 once
 * MCLK (24 MHz) flows.
 */
#define I2C_ADDR 0x20

#define SENSOR_NUM 0x2
#define SENSOR_NAME "sc1220iot_mipi"
#define SENSOR_NAME_2 "sc1220iot_mipi_2"

static int sc1220iot_sensor_vts;

/*
 * The default register settings — empty by design (see header comment).
 */
static struct regval_list sensor_default_regs[] = {

};

/*
 * Full-resolution linear mode, 4000x3000 (no binning), vendor FAE
 * settings V1P13_20260227 "122XS_FULL" (SmartSens delivery 2026-09-09,
 * Dothinkey format; original .ini kept beside this driver). Config
 * cross-checks against the board: SlaveID 0x6c == our 7-bit 0x10,
 * 2-lane MIPI RAW10, MCLK 24 MHz. Timing: final HTS 0x046a, VTS
 * {0x320e,0x320f} = 0x0c70 (3188), stream-on 0x0100=0x01 + the
 * 0x36e9/0x37f9 clock-enable dance rides INSIDE the table (vendor
 * ordering — do not reorder). The 2-lane payload at ~30 fps sits near
 * the D-PHY 2.5 Gbps/lane ceiling; if the link is marginal, ask FAE
 * for the 3264x2248 or binned variant (the config header hints both).
 */
/*
 * V2H2-binned full-FOV mode, 2000x1500 @ 30 fps, vendor FAE config
 * "122XS_FULL V2H2" (SmartSens Cleaned_0x03 delivery, 24 MHz input,
 * RAW10, 2-lane DPHY 1440 Mbps). Binning quarter-rate 4:1 photons per
 * output pixel, lane rate 1440M (vs the full-res 2064M) keeps the
 * default 300 MHz CSI top clock comfortable and doubles the frame
 * rate vs the 12M-halved center-crop bench mode. Exposure/gain block
 * below is bench-calibrated (957-line-era values rescaled to the
 * 8.0 us line): 2500 lines = 20.0 ms = two full 50 Hz light periods
 * (1250-line units, anti-flicker), analog {01,20} = unity, digital
 * {05,00} = 10x (dgain reg/0x80 = multiplier; V2H2 averages
 * rather than sums, so binning gives no free stops — 10x dgain lands
 * mean ~98, p95 181, frame-to-frame 0.00%). Vendor ordering preserved — do not reorder; the
 * 0x36e9/0x37f9 clock dance and final {0x0100,0x01} ride in-table.
 */
static struct regval_list sensor_2000x1500_bin_regs[] = {
	{0x0103, 0x01}, {0x2103, 0x01}, {0x36e9, 0x80}, {0x37f9, 0x80}, {0x36ea, 0x1e}, {0x36eb, 0x1e},
	{0x36ec, 0xcb}, {0x36ed, 0x18}, {0x37fa, 0x09}, {0x37fb, 0xe7}, {0x37fc, 0x94}, {0x37fd, 0x04},
	{0x1480, 0x00}, {0x1800, 0x01}, {0x2001, 0x77}, {0x2002, 0x00}, {0x2003, 0x00}, {0x263b, 0x0e},
	{0x263c, 0x02}, {0x3018, 0x3a}, {0x301f, 0x03}, {0x302b, 0xff}, {0x302d, 0xff}, {0x3035, 0xff},
	{0x305f, 0x01}, {0x309c, 0xf0}, {0x3200, 0x00}, {0x3201, 0x00}, {0x3202, 0x00}, {0x3203, 0x10},
	{0x3204, 0x0f}, {0x3205, 0xdf}, {0x3206, 0x0b}, {0x3207, 0xef}, {0x3208, 0x07}, {0x3209, 0xd0},
	{0x320a, 0x05}, {0x320b, 0xd0}, {0x320c, 0x03}, {0x320d, 0x20}, {0x320e, 0x06}, {0x320f, 0x96},	/* Y=0x05D0=1488 (16-aligned) / HTS 800 / VTS 1686 — the FAE 576M
									 * profile (2026-10-16 ini); the 1440M-era
									 * 324/4166 timing breaks at the halved
									 * lane rate */
	{0x3210, 0x00}, {0x3211, 0x10}, {0x3212, 0x00}, {0x3213, 0x0a}, {0x3214, 0x31}, {0x3215, 0x31},
	{0x321d, 0x04}, {0x3220, 0x11}, {0x3221, 0x66}, {0x3223, 0xd4}, {0x3230, 0x00}, {0x3231, 0x00},	/* 0x66 = the FAE default; this entry is rewritten per camera at
	 * stream-on from flip0/flip1 (0x00 none / 0x06 mirror / 0x60 flip /
	 * 0x66 both — see sensor_formats[] for the Bayer code that goes with
	 * each). Bench 2026-09-18 called 0x06/0x00 "degraded" and 0x00/0x60
	 * "green collapse": the collapse was the wrong Bayer code (fixed
	 * 12-03), what remains with 0x00 and 0x06 is edge aliasing on
	 * high-contrast diagonals (decimation jaggies) — most likely the
	 * companion regs 0x45f5..f7 (datasheet table 2-12) need per-
	 * orientation values; they keep the FAE figures here. */
	{0x3235, 0x00}, {0x3236, 0x40}, {0x323a, 0x04}, {0x3240, 0x00}, {0x3241, 0x00}, {0x3242, 0x00},
	{0x3243, 0x0f}, {0x3253, 0x30}, {0x3270, 0x00}, {0x3271, 0x80}, {0x3272, 0x00}, {0x3273, 0x8f},
	{0x3280, 0x0d}, {0x32ba, 0x00}, {0x32bb, 0xf0}, {0x32d1, 0x38}, {0x32d3, 0x03}, {0x32e4, 0x12},
	{0x3301, 0x18}, {0x3302, 0x14}, {0x3304, 0x38}, {0x3305, 0x00}, {0x3306, 0x28}, {0x3308, 0x14},
	{0x330a, 0x00}, {0x330b, 0x70}, {0x330d, 0x18}, {0x330e, 0x18}, {0x330f, 0x08}, {0x3310, 0x02},
	{0x331e, 0x29}, {0x3347, 0x0f}, {0x334a, 0x12}, {0x3362, 0xf2}, {0x33ad, 0x24}, {0x33ae, 0x12},
	{0x33b2, 0x60}, {0x33b3, 0x28}, {0x3498, 0xff}, {0x3609, 0x09}, {0x360a, 0x08}, {0x3616, 0x0c},
	{0x3632, 0x34}, {0x3635, 0x23}, {0x363b, 0x06}, {0x363c, 0x0e}, {0x363d, 0x0d}, {0x3648, 0x8b},
	{0x3650, 0x88}, {0x3651, 0x8c}, {0x3654, 0x40}, {0x3656, 0x1c}, {0x3657, 0x53}, {0x365a, 0xd9},
	{0x365b, 0x1c}, {0x3660, 0xc0}, {0x3661, 0xb0}, {0x3662, 0xc0}, {0x3663, 0xf0}, {0x3664, 0x08},
	{0x3665, 0x00}, {0x3666, 0x08}, {0x3668, 0xc0}, {0x3669, 0xb0}, {0x366a, 0xc0}, {0x366b, 0xf0},
	{0x366c, 0x08}, {0x366d, 0x00}, {0x366e, 0x08}, {0x3680, 0x34}, {0x3681, 0x34}, {0x3682, 0x34},
	{0x3683, 0x34}, {0x3684, 0x00}, {0x3685, 0x18}, {0x3686, 0x78}, {0x36a4, 0x00}, {0x36a5, 0x44},
	{0x36a6, 0x44}, {0x36aa, 0x04}, {0x36ab, 0x04}, {0x36ac, 0x04}, {0x36de, 0x00}, {0x36df, 0x00},
	{0x36e0, 0x00}, {0x36e1, 0x06}, {0x36e2, 0x06}, {0x36e3, 0x0e}, {0x36e4, 0x38}, {0x36e5, 0x00},
	{0x36e8, 0x01}, {0x36f0, 0x08}, {0x36f1, 0x18}, {0x36f2, 0x78}, {0x36fd, 0x40}, {0x36fe, 0x44},
	{0x36ff, 0x04}, {0x370e, 0x26}, {0x370f, 0x40}, {0x3729, 0x03}, {0x372b, 0x38}, {0x372e, 0x7a},
	{0x3770, 0x38}, {0x3771, 0x50}, {0x3772, 0x58}, {0x3773, 0x58}, {0x3774, 0x38}, {0x3775, 0x6c},
	{0x3776, 0x6c}, {0x3777, 0x60}, {0x3778, 0x62}, {0x3779, 0x60}, {0x377a, 0x08}, {0x377b, 0x18},
	{0x377c, 0x38}, {0x377d, 0x00}, {0x377e, 0x08}, {0x377f, 0x18}, {0x3780, 0x38}, {0x3781, 0x78},
	{0x3782, 0xf8}, {0x3784, 0x00}, {0x3785, 0x40}, {0x3786, 0x44}, {0x3787, 0x44}, {0x3788, 0x04},
	{0x378a, 0x38}, {0x378b, 0x50}, {0x378c, 0x58}, {0x378d, 0x58}, {0x378e, 0x38}, {0x378f, 0x6c},
	{0x3790, 0x6c}, {0x3791, 0x60}, {0x3792, 0x62}, {0x3793, 0x60}, {0x3794, 0x08}, {0x3795, 0x18},
	{0x3796, 0x38}, {0x3797, 0x00}, {0x3798, 0x08}, {0x3799, 0x18}, {0x379a, 0x38}, {0x379b, 0x78},
	{0x379c, 0xf8}, {0x379e, 0x00}, {0x379f, 0x40}, {0x37a0, 0x44}, {0x37a1, 0x44}, {0x37a2, 0x04},
	{0x37b1, 0x7a}, {0x37b2, 0x7a}, {0x37b3, 0x7a}, {0x37b4, 0x7e}, {0x37b5, 0x08}, {0x37b6, 0x00},
	{0x37b7, 0x08}, {0x37b9, 0x40}, {0x37ba, 0x04}, {0x37bc, 0x05}, {0x37bd, 0x45}, {0x37be, 0x45},
	{0x37bf, 0x45}, {0x37c0, 0x08}, {0x37c1, 0x00}, {0x37c2, 0x08}, {0x37c4, 0x40}, {0x37c5, 0x04},
	{0x37f5, 0x10}, {0x37f6, 0x0a}, {0x37f7, 0x07}, {0x37f8, 0xb8}, {0x3903, 0x04}, {0x3905, 0x0f},
	{0x3907, 0x00}, {0x3908, 0x40}, {0x3919, 0x00}, {0x391a, 0x39}, {0x391b, 0x2f}, {0x391c, 0x29},
	{0x391d, 0x18}, {0x391f, 0x41}, {0x3922, 0x02}, {0x3924, 0x02}, {0x3926, 0xe6}, {0x3963, 0x00},
	{0x397b, 0x00}, {0x3993, 0x00}, {0x39c9, 0xb0}, {0x39dd, 0x09}, {0x39de, 0x06}, {0x39e7, 0x05},
	{0x39e8, 0x04}, {0x39e9, 0x80}, {0x39f0, 0x41}, {0x39fa, 0x80}, {0x39fe, 0x43}, {0x3b00, 0x00},
	{0x3b01, 0x10}, {0x3b02, 0x00}, {0x3b03, 0x10}, {0x3b04, 0x20}, {0x3b05, 0x30}, {0x3b06, 0x20},
	{0x3b07, 0x30}, {0x3b08, 0x01}, {0x3b09, 0x10}, {0x3b0a, 0x01}, {0x3b0b, 0x10}, {0x3b0c, 0x21},
	{0x3b0d, 0x31}, {0x3b0e, 0x21}, {0x3b0f, 0x31}, {0x3b10, 0x02}, {0x3b11, 0x10}, {0x3b12, 0x02},
	{0x3b13, 0x10}, {0x3b14, 0x22}, {0x3b15, 0x32}, {0x3b16, 0x22}, {0x3b17, 0x32}, {0x3b18, 0x03},
	{0x3b19, 0x10}, {0x3b1a, 0x03}, {0x3b1b, 0x10}, {0x3b1c, 0x23}, {0x3b1d, 0x33}, {0x3b1e, 0x23},
	{0x3b1f, 0x33}, {0x3b20, 0x00}, {0x3b21, 0x10}, {0x3b22, 0x00}, {0x3b23, 0x10}, {0x3b24, 0x20},
	{0x3b25, 0x30}, {0x3b26, 0x20}, {0x3b27, 0x30}, {0x3b28, 0x01}, {0x3b29, 0x10}, {0x3b2a, 0x01},
	{0x3b2b, 0x10}, {0x3b2c, 0x21}, {0x3b2d, 0x31}, {0x3b2e, 0x21}, {0x3b2f, 0x31}, {0x3b30, 0x02},
	{0x3b31, 0x10}, {0x3b32, 0x02}, {0x3b33, 0x10}, {0x3b34, 0x22}, {0x3b35, 0x32}, {0x3b36, 0x22},
	{0x3b37, 0x32}, {0x3b38, 0x03}, {0x3b39, 0x10}, {0x3b3a, 0x03}, {0x3b3b, 0x10}, {0x3b3c, 0x23},
	{0x3b3d, 0x33}, {0x3b3e, 0x23}, {0x3b3f, 0x33}, {0x3c01, 0x4c}, {0x3c08, 0x00}, {0x3c09, 0x00},
	{0x3c0a, 0x80}, {0x3c0b, 0x00}, {0x3c0c, 0x00}, {0x3c0d, 0x10}, {0x3c0e, 0x00}, {0x3c0f, 0x00},
	{0x3c10, 0x10}, {0x3c11, 0x00}, {0x3c12, 0x00}, {0x3c13, 0x10}, {0x3c14, 0x00}, {0x3c15, 0x18},
	{0x3c16, 0x78}, {0x3c17, 0x44}, {0x3c18, 0x04}, {0x3c24, 0x20}, {0x3c2b, 0x04}, {0x3c77, 0xc1},
	{0x3c7e, 0x1f}, {0x3c85, 0x21}, {0x3e01, 0x02}, {0x3e02, 0x00}, {0x3e03, 0x03},	/* exposure/AE block = FAE 576M ini VERBATIM (3e03=0x03 per ini;
									 * 3e00/3e06-09 are NOT in the ini — removed, sensor defaults stand;
									 * exp stays < VTS via exp_cap so the old VTS-stretch trap can't fire) */
	{0x3e18, 0x01}, {0x3e19, 0xb4},
	{0x3e1f, 0x05}, {0x3e29, 0x13}, {0x3e6e, 0xff}, {0x3f01, 0x22}, {0x3f16, 0x80}, {0x4200, 0x0f},
	{0x4201, 0x41}, {0x4208, 0x00}, {0x4209, 0x08}, {0x420a, 0x00}, {0x420b, 0x18}, {0x420c, 0x00},
	{0x420d, 0x38}, {0x420e, 0x00}, {0x420f, 0x78}, {0x4210, 0x18}, {0x4211, 0x18}, {0x4212, 0x18},
	{0x4213, 0x18}, {0x4214, 0x04}, {0x4215, 0x00}, {0x4216, 0x04}, {0x4217, 0x08}, {0x4218, 0x04},
	{0x4219, 0x18}, {0x421a, 0x04}, {0x421b, 0x38}, {0x421c, 0x18}, {0x421d, 0x28}, {0x421e, 0x28},
	{0x421f, 0x30}, {0x4220, 0x00}, {0x4221, 0x78}, {0x4222, 0x04}, {0x4223, 0x00}, {0x4224, 0x04},
	{0x4225, 0x78}, {0x4226, 0x38}, {0x4228, 0x00}, {0x4229, 0x28}, {0x422a, 0x00}, {0x422b, 0x28},
	{0x422c, 0x00}, {0x422d, 0x28}, {0x422e, 0x04}, {0x422f, 0x78}, {0x4244, 0x00}, {0x4245, 0x78},
	{0x4246, 0x04}, {0x4247, 0x00}, {0x4248, 0x04}, {0x4249, 0x78}, {0x424c, 0x00}, {0x424d, 0x72},
	{0x424e, 0x00}, {0x424f, 0x72}, {0x4250, 0x00}, {0x4251, 0x70}, {0x4268, 0x00}, {0x4269, 0x38},
	{0x426a, 0x04}, {0x426b, 0x00}, {0x426c, 0x04}, {0x426d, 0x38}, {0x426e, 0x04}, {0x426f, 0x78},
	{0x4272, 0x28}, {0x4273, 0x28}, {0x4274, 0x28}, {0x4275, 0x28}, {0x4298, 0x00}, {0x4299, 0x38},
	{0x429a, 0x04}, {0x429b, 0x00}, {0x429c, 0x04}, {0x429d, 0x38}, {0x429e, 0x04}, {0x429f, 0x78},
	{0x42a2, 0x60}, {0x42a3, 0x60}, {0x42a4, 0x60}, {0x42a5, 0x60}, {0x4372, 0x1f}, {0x43f1, 0x1f},
	{0x4412, 0x01}, {0x4424, 0x02}, {0x4509, 0x1a}, {0x450d, 0x16}, {0x4517, 0x06}, {0x4552, 0xdd},
	{0x4558, 0x20}, {0x4559, 0x20}, {0x455a, 0x20}, {0x457a, 0x02}, {0x457b, 0x40}, {0x457c, 0x02},	/* 457x lane-timing = FAE 576M values */
	{0x457d, 0x40}, {0x457e, 0x02}, {0x457f, 0x40}, {0x4580, 0x02}, {0x4581, 0x40}, {0x4582, 0x00},
	{0x4583, 0x18}, {0x4584, 0x78}, {0x4586, 0x24}, {0x4587, 0x04}, {0x45f0, 0x28}, {0x45f3, 0x32},
	{0x45f4, 0x10}, {0x45f5, 0x76}, {0x45f6, 0x54}, {0x45f7, 0x05}, {0x4600, 0x00}, {0x4800, 0x24},
	{0x480c, 0x00}, {0x4816, 0x40}, {0x4837, 0x16}, {0x4879, 0x40}, {0x4916, 0x00}, {0x4c00, 0x2a},
	{0x4ead, 0x00}, {0x4eae, 0x3a}, {0x4f5d, 0x31}, {0x4f87, 0x13}, {0x4f95, 0x09}, {0x5000, 0x0e},
	{0x5001, 0x87}, {0x5003, 0xe0}, {0x5006, 0x74}, {0x500e, 0x00}, {0x5015, 0x03}, {0x5016, 0x55},
	{0x5017, 0x55}, {0x5062, 0x03}, {0x5065, 0x00}, {0x5069, 0x01}, {0x506d, 0x01}, {0x529a, 0x0a},
	{0x5400, 0x03}, {0x5427, 0x08}, {0x550e, 0x14}, {0x550f, 0xa8}, {0x555d, 0x14}, {0x555e, 0xa8},
	{0x555f, 0x14}, {0x5560, 0xa8}, {0x5561, 0x14}, {0x5562, 0xa8}, {0x5566, 0x2f}, {0x570a, 0x32},
	{0x570f, 0x32}, {0x5714, 0x32}, {0x5719, 0x32}, {0x5743, 0x31}, {0x57be, 0x0c}, {0x5820, 0x00},
	{0x5821, 0xff}, {0x582e, 0x00}, {0x582f, 0xff}, {0x5861, 0x00}, {0x58ae, 0x00}, {0x5988, 0xf8},	/* 0x58ae=0 per FAE 576M ini */
	{0x59c8, 0xf8}, {0x5c02, 0x4f}, {0x6000, 0x31}, {0x6202, 0x03}, {0x624a, 0x11}, {0x624b, 0x01},
	{0x624c, 0x02}, {0x6b06, 0x33}, {0x6b0a, 0x05}, {0x6b6c, 0xc0}, {0x6b6d, 0x00}, {0x6b6e, 0xc0},
	{0x6b6f, 0x00}, {0x6b78, 0x10}, {0x6b7a, 0x10}, {0x6b7c, 0x51}, {0x73d8, 0x77}, {0x36e9, 0x0c},
	{0x37f9, 0x0f},
};




static struct regval_list sensor_fmt_raw[] = {

};

static int sc1220iot_sensor_vts_update(struct v4l2_subdev *sd)
{
	struct sensor_info *info = to_state(sd);

	if (info->current_wins == NULL)
		return -1;
	sc1220iot_sensor_vts = info->current_wins->vts;
	return 0;
}

/*
 * Windowed variants of the V2H2 mode (1080p / 720p): same readout
 * engine, same HTS/VTS (30fps timing and the 2500-line AE clamp carry
 * over untouched) — only the ACTIVE window shrinks, so the MIPI
 * payload per line drops with the width. Output-window regs
 * 0x3208..0x320b are in binned pixels; out-starts recentered
 * symmetrically, which is mirror-invariant under the 0x3221=0x66
 * readout. Runs AFTER the shared base table (set_size hook).
 */
static int sc1220iot_win_1080p(struct v4l2_subdev *sd)
{
	struct sensor_info *info = to_state(sd);

	if (info->current_wins == NULL)
		return -1;
	/* 1920 = 0x0780, 1080 = 0x0438; center: col 16+40=56, row 10+210=220 */
	sensor_write(sd, 0x3208, 0x07); sensor_write(sd, 0x3209, 0x80);
	sensor_write(sd, 0x320a, 0x04); sensor_write(sd, 0x320b, 0x38);
	sensor_write(sd, 0x3210, 0x00); sensor_write(sd, 0x3211, 0x38);
	sensor_write(sd, 0x3212, 0x00); sensor_write(sd, 0x3213, 0xdc);
	sc1220iot_sensor_vts_update(sd);
	return 0;
}

static int sc1220iot_win_720p(struct v4l2_subdev *sd)
{
	struct sensor_info *info = to_state(sd);

	if (info->current_wins == NULL)
		return -1;
	/* 1280 = 0x0500, 720 = 0x02d0; center: col 16+360=416, row 10+390=400 */
	sensor_write(sd, 0x3208, 0x05); sensor_write(sd, 0x3209, 0x00);
	sensor_write(sd, 0x320a, 0x02); sensor_write(sd, 0x320b, 0xd0);
	sensor_write(sd, 0x3210, 0x01); sensor_write(sd, 0x3211, 0xa0);
	sensor_write(sd, 0x3212, 0x01); sensor_write(sd, 0x3213, 0x90);
	sc1220iot_sensor_vts_update(sd);
	return 0;
}

/*
 * One line per real AE step, not two per register write: the AE steps a
 * few times a second while it converges and that filled the kernel log.
 * In milliseconds and multiples, printed when the exposure moved by a
 * millisecond or the gain by an eighth since the last line (small steps
 * at most twice a second); nothing once the AE has settled.
 */
static void ae_print(struct sensor_info *info, unsigned int lines, int ana_x10,
		     int dig_x10, int clipped)
{
	static struct {
		struct sensor_info *owner;
		unsigned int ms_x100;
		int total_x10;
		int clipped;
		unsigned long at;
	} last[2];
	struct sensor_win_size *w = info->current_wins;
	unsigned int ms_x100;
	int total_x10 = ana_x10 * dig_x10 / 10;
	int i;

	if (!w || !w->pclk || !w->hts)
		return;
	ms_x100 = (unsigned int)((unsigned long long)lines * w->hts * 100000 / w->pclk);
	for (i = 0; i < 2 && last[i].owner && last[i].owner != info; i++)
		;
	if (i == 2)
		return;
	if (last[i].owner == info && clipped == last[i].clipped) {
		int dms = abs((int)ms_x100 - (int)last[i].ms_x100);
		int dg = abs(total_x10 - last[i].total_x10);
		/* a settled AE that trembles by a line or two stays silent; a
		 * slow ramp gets a line per millisecond or per eighth */
		if (dms < 100 && dg * 8 < last[i].total_x10)
			return;
		if (dms < 400 && dg * 2 < last[i].total_x10 &&
		    time_before(jiffies, last[i].at + msecs_to_jiffies(500)))
			return;
	}
	sensor_print("sc1220iot ae: exp %u.%02u ms (%u lines, max %d) gain %d.%dx (ana %d.%dx, dig %d.%dx)%s\n",
		     ms_x100 / 100, ms_x100 % 100, lines, exp_cap,
		     total_x10 / 10, total_x10 % 10, ana_x10 / 10, ana_x10 % 10,
		     dig_x10 / 10, dig_x10 % 10,
		     clipped ? ", clipped to the gain cap" : "");
	last[i].owner = info;
	last[i].ms_x100 = ms_x100;
	last[i].total_x10 = total_x10;
	last[i].clipped = clipped;
	last[i].at = jiffies;
}

static int sensor_s_exp(struct v4l2_subdev *sd, unsigned int exp_val,
			unsigned int exp_short, unsigned int *lines_out)
{
	data_type explow, expmid, exphigh;
	struct sensor_info *info = to_state(sd);
	unsigned int vts, lines;

	if (exp_val < 16)
		exp_val = 16;

	if (exp_lock) {
		sensor_print("sc1220iot exp<- IGNORED (exp_lock): q4=%d\n", exp_val);
		return 0;
	}

	/*
	 * LAYOUT (bench-proven 2026-09-18): exposure is a BIG-ENDIAN
	 * 16-bit LINE count at {0x3e01, 0x3e02} — {0x7d,0x00} was
	 * 0x7d00=32000 lines (stretched VTS 32008 measured), {0x18,0x00}
	 * was 0x1800=6144 lines (stretched VTS 6152 measured). The VIN
	 * hands us a Q4 value (lines*16) — convert with >>4.
	 *
	 * STRICT CLAMP: a raw value > VTS makes the sensor auto-stretch
	 * VTS (frame time balloons, ISP AE desyncs and oscillates).
	 * Never let a write exceed the frame length.
	 */
	{
		data_type aec = 0;
		sensor_read(sd, 0x3e03, &aec);
		/* bit0 = sensor-internal AEC, bit1 = manual exposure enable */
		sensor_write(sd, 0x3e03, (aec & 0xfe) | 0x02);
	}

	vts = sc1220iot_sensor_vts ? sc1220iot_sensor_vts : 3188;
	lines = exp_val >> 4;
	/* V2H2 datasheet table 2-6: exposure register steps in UNITS OF 2
	 * LINES — an odd line count is out of spec. Round DOWN to even,
	 * floor at the spec minimum 8. */
	if (lines > 8)
		lines &= ~1;
	else
		lines = 8;
	if (lines < 1)
		lines = 1;
	/* Exposure ceiling with READOUT MARGIN, not vts-8: full-duty
	 * integration (4158 of 4166 lines) fights the rolling readout and
	 * the frames go BLACK — the AE then pushes harder and deadlocks
	 * in the dark (bench 2026-09-18 night: luma 19 in a lit room,
	 * gain oscillating 40-44). 2500 lines = 20.0 ms = two full 50 Hz
	 * light periods (anti-flicker) and ~40% frame duty. */
	if (lines > exp_cap)
		lines = exp_cap;

	exphigh = 0;
	expmid = (unsigned char)(0xff & (lines >> 8));
	explow = (unsigned char)(0xff & lines);

	sensor_write(sd, 0x3e02, explow);
	sensor_write(sd, 0x3e01, expmid);
	sensor_write(sd, 0x3e00, exphigh);
	if (lines_out) {
		*lines_out = lines;
	} else {
		data_type rb0 = 0, rb1 = 0, rb2 = 0, rb3 = 0;
		sensor_read(sd, 0x3e00, &rb0); sensor_read(sd, 0x3e01, &rb1);
		sensor_read(sd, 0x3e02, &rb2); sensor_read(sd, 0x3e03, &rb3);
		sensor_print("sc1220iot exp<- q4=%d -> %d lines (max %d): rb 0x%02x%02x%02x aec=0x%02x\n",
			exp_val, lines, exp_cap, rb0, rb1, rb2, rb3);
	}
	sensor_dbg("sensor_set_exp = %d lines Done!\n", lines);

	info->exp = exp_val;
	return 0;
}

static int sensor_g_exp(struct v4l2_subdev *sd, __s32 *value)
{
	struct sensor_info *info = to_state(sd);
	*value = info->exp;
	return 0;
}

static int sensor_g_gain(struct v4l2_subdev *sd, __s32 *value)
{
	struct sensor_info *info = to_state(sd);
	*value = info->gain;
	return 0;
}

/*
 * SmartSens analog gain ladder (same 0x3e08/0x3e09 + digital
 * 0x3e06/0x3e07 family as the other SC sensors in this tree).
 */
static int sensor_s_gain(struct v4l2_subdev *sd, int gain_val, int *ana_x10,
			 int *dig_x10_out)
{
	struct sensor_info *info = to_state(sd);
	data_type gainlow = 0;
	data_type gainhigh = 0;
	data_type gaindiglow = 0x80;
	data_type gaindighigh = 0x00;
	int step_x10 = 10, dig_step_x10 = 10;

	if (gain_lock) {
		sensor_print("sc1220iot gain<- IGNORED (gain_lock): %d\n", gain_val);
		return 0;
	}

	/*
	 * Analog-first gain ladder (bench 2026-09-20 calibration, binning
	 * mode, fine 0x3e09=0x20): 0x3e08 is a ~binary coarse ANALOG gain —
	 * 0x01=1x, 0x02=2x, 0x04=4x, 0x08=8x, 0x10=16x, 0x20=32x. Pick the
	 * largest step not exceeding the command and let the digital gain
	 * (0x3e06:0x3e07, reg/0x80) bridge the remainder (>=1.0x): the map
	 * is continuous and monotonic — no rail-crossing step, so no AE
	 * limit cycle — and amplification is mostly analog (pre-ADC,
	 * SNR-clean). The old two-rail map (1x / {80,00}~20x) jumped ~2x per
	 * crossing and limit-cycled the AE (1s period, white-area repro).
	 */
	{
		static const unsigned char coarse[6] = {0x01, 0x02, 0x04, 0x08, 0x10, 0x20};
		static const int coarse_x10[6] = {10, 20, 40, 80, 160, 320};
		int total_x10 = (gain_val * 10) / 16;	/* 16 units = 1.0x */
		int i, dig_x10;

		for (i = 5; i > 0; i--) {
			if (total_x10 >= coarse_x10[i])
				break;
		}
		dig_x10 = (total_x10 * 10 + coarse_x10[i] - 1) / coarse_x10[i];
		if (dig_x10 < 10)
			dig_x10 = 10;		/* digital floor 1.0x */
		if (dig_x10 > 160)
			dig_x10 = 160;		/* digital ceiling 16x */
		gainhigh = coarse[i];
		gainlow = 0x20;
		gaindighigh = (unsigned char)((dig_x10 * 0x80 / 10) >> 8);
		gaindiglow = (unsigned char)((dig_x10 * 0x80 / 10) & 0xff);
		step_x10 = coarse_x10[i];
		dig_step_x10 = dig_x10;
	}

	sensor_write(sd, 0x3e09, (unsigned char)gainlow);
	sensor_write(sd, 0x3e08, (unsigned char)gainhigh);
	sensor_write(sd, 0x3e07, (unsigned char)gaindiglow);
	sensor_write(sd, 0x3e06, (unsigned char)gaindighigh);
	if (ana_x10) {
		*ana_x10 = step_x10;
		*dig_x10_out = dig_step_x10;
	} else {
		sensor_print("sc1220iot gain<- %d: ana 0x%02x%02x dig 0x%02x%02x\n",
			     gain_val, gainhigh, gainlow, gaindighigh, gaindiglow);
	}

	sensor_dbg("sensor_set_anagain = %d, 0x%x, 0x%x Done!\n", gain_val,
		   gainhigh, gainlow);
	info->gain = gain_val;

	return 0;
}

static int sensor_s_exp_gain(struct v4l2_subdev *sd,
			     struct sensor_exp_gain *exp_gain)
{
	struct sensor_info *info = to_state(sd);
	int exp_val, gain_val, clipped;
	unsigned int lines = 0;
	int ana_x10 = 10, dig_x10 = 10;
	int shutter, frame_length;
	struct sensor_win_size *wsize = info->current_wins;

	if (wsize == NULL)
		return -1;

	/* exp_lock gates the WHOLE call, including the VTS rewrite above:
	 * with manual AE the ISP keeps commanding long exposure (its stats
	 * path is broken), and its frame_length math re-wrote VTS to
	 * garbage (bench 2026-09-18: VTS ended at 4x-exposure-ish 0x2713,
	 * fps collapsed 30 -> 12.5; timing regs are unwritable while
	 * streaming, so the only good value is the init-table one). */
	if (exp_lock) {
		sensor_print("sc1220iot exp_gain<- IGNORED (exp_lock): q4 exp=%d gain=%d\n",
			     exp_gain->exp_val, exp_gain->gain_val);
		return 0;
	}

	exp_val = exp_gain->exp_val;
	gain_val = exp_gain->gain_val;

	if (gain_val < 1 * 16)
		gain_val = 16;
	if (exp_val > 0xfffff)
		exp_val = 0xfffff;
	clipped = gain_cap > 0 && gain_val > gain_cap;
	if (clipped)
		gain_val = gain_cap;

	/* Skip redundant writes: a converged AE re-sends identical exp/gain
	 * ~3x/s and every register burst risks one torn frame (mid-frame VTS
	 * rewrite + no group-hold on the exp/gain regs). Torn frames show as
	 * a green strip at display top (readout tail under 180-deg rotation)
	 * or whole-frame magenta when the analog-rail switch lands mid-frame
	 * (bench 2026-09-20). */
	{
		/* PER-CAMERA dedup (exp_save/gain_save in sensor_info): the old
		 * function-local statics were SHARED by both instances — in dual
		 * each camera's write reset the other's cache, dedup never
		 * matched, and a converged AE kept writing identical values
		 * forever (bus never goes quiet; single was quiet only because
		 * the cache had one owner). */
		if (exp_val == info->exp_save && gain_val == info->gain_save)
			return 0;
		info->exp_save = exp_val;
		info->gain_save = gain_val;
	}

	shutter = exp_val >> 4;
	/* NEVER stretch VTS to fit a longer exposure: with the AE live it
	 * commands beyond frame time when the scene needs more light, the
	 * stretch collapsed 30fps to 12.5 (bench 2026-09-18, VTS 4166 ->
	 * 10003). s_exp below already clamps the exposure register to
	 * vts-8, so the AE hits its exposure ceiling and raises GAIN to
	 * converge instead — exposure-first/gain-fallback, fps intact. */
	frame_length = sc1220iot_sensor_vts;

	/* Group hold per THIS sensor's datasheet §2.2 (reg 0x3800): group 1
	 * pack 0x01 / end 0x11 / release-at-frame-end 0x41 — exp+gain land
	 * atomically at one frame boundary. Without it each bare write can
	 * take effect mid-frame (disturbed frame per AE update; the manual's
	 * mechanism was verified against the offline TDM wedge, bench
	 * 2026-11-13: AE converges cleanly with group hold, wedges without).
	 * The SDK's 0x3812 convention belongs to other SC parts, NOT this
	 * one. VTS stays OUT of the group (packing it stalled the sensor,
	 * bench 2026-11-11). */
	sensor_write(sd, 0x3800, 0x01);

	/* VTS {0x326d, 0x320e, 0x320f} must stay a multiple of 4 */
	sensor_write(sd, 0x320f, frame_length & 0xFF);
	sensor_write(sd, 0x320e, (frame_length >> 8) & 0xFF);

	sensor_s_exp(sd, exp_val, 0, &lines);
	sensor_s_gain(sd, gain_val, &ana_x10, &dig_x10);
	ae_print(info, lines, ana_x10, dig_x10, clipped);

	sensor_write(sd, 0x3800, 0x11);
	sensor_write(sd, 0x3800, 0x41);

	info->exp = exp_val;
	info->gain = gain_val;
	return 0;
}

static int sensor_s_fps(struct v4l2_subdev *sd, struct sensor_fps *fps)
{
	struct sensor_info *info = to_state(sd);
	struct sensor_win_size *wsize = info->current_wins;

	if (wsize == NULL)
		return -1;

	sc1220iot_sensor_vts = wsize->pclk / fps->fps / wsize->hts;
	return 0;
}

/*
 * Mounting of each camera from the device tree: the sensorN node's
 * sensorN_rotation (degrees, relative to camera 1's upright picture)
 * turns the readout at the source, so "no flip" means an upright picture
 * on every camera. Only 0 and 180 exist here: a quarter turn would need
 * a transposed readout, which the sensor cannot do.
 */
static int sensor_mount_rotation(int idx)
{
	struct device_node *np;
	const char *mname = idx ? SENSOR_NAME_2 : SENSOR_NAME;
	char name[32];
	u32 rot = 0;
	int n;

	for_each_node_with_property(np, "device_type") {
		if (sscanf(of_get_property(np, "device_type", NULL), "sensor%d", &n) != 1 ||
		    n < 0 || n > 9)
			continue;
		snprintf(name, sizeof(name), "sensor%d_mname", n);
		if (of_property_match_string(np, name, mname) != 0)
			continue;
		snprintf(name, sizeof(name), "sensor%d_rotation", n);
		if (of_property_read_u32(np, name, &rot) != 0)
			rot = 0;
		if (rot != 0 && rot != 180) {
			sensor_err("sensor%d_rotation %u: only 0 and 180, using 0\n", n, rot);
			rot = 0;
		}
		of_node_put(np);
		return rot;
	}
	return 0;
}

/* Orientation at the sensor (register 0x3221), per camera so a module
 * mounted the other way round needs no software flip: flip0 = the built-in
 * camera (sc1220iot_mipi), flip1 = the camera-module one (sc1220iot_mipi_2).
 * Both start from the device tree (flipN_base keeps that starting value for
 * the API, which reports flips relative to it) and stay runtime knobs.
 *   0 none (0x00)   1 mirror / hflip (0x06)   2 flip / vflip (0x60)   3 both (0x66)
 * The Bayer phase turns with the readout, so the value also selects the
 * mbus code the pipeline is told (sensor_formats[value], i.e. the ISP
 * demosaic order). The register goes in through the FAE table at the next
 * stream-on; the format entry is switched at once (the video node
 * negotiates it before stream-on). 3 = the FAE table's own 0x66. */
static int flip0 = 3, flip1 = 3;
static int flip0_base = 3, flip1_base = 3; /* the device tree's mounting */
static struct sensor_info *flip_info[2];   /* [0] built-in, [1] camera module */

static const data_type sensor_flip_reg[4] = { 0x00, 0x06, 0x60, 0x66 };

/* Flip needs a companion set (datasheet table 2-12, Fullsize V2H2); the
 * FAE table carries the flip-off values with flip ON. Bench 12-03 (every
 * combination recorded, registers read back): the datasheet's two sets
 * are INVERTED for this binning mode — the FAE "flip-off" values give the
 * clean readout for the flip-ON directions (0x60, 0x66) and the datasheet
 * "flip-on" values for the flip-OFF ones (0x00, 0x06); the other pairing
 * zigzags line by line. The set also shifts the Bayer phase by one column,
 * which sensor_flip_code below follows. flip_comp: 1 = that rule (default),
 * 2 = flip-on set always, 0 = FAE values always (bench). */
static int flip_comp = 1;
module_param(flip_comp, int, 0644);

static const struct regval_list sensor_flip_on_regs[] = {
	{0x45f0, 0x20}, {0x45f3, 0x01}, {0x45f4, 0x23},
	{0x45f5, 0x45}, {0x45f6, 0x67}, {0x45f7, 0x0a},
};
static const struct regval_list sensor_flip_off_regs[] = {
	{0x45f0, 0x28}, {0x45f3, 0x32}, {0x45f4, 0x10},
	{0x45f5, 0x76}, {0x45f6, 0x54}, {0x45f7, 0x05},
};

/* rewrite `table` entries whose address matches `set` */
static void table_patch(struct regval_list *table, int n,
			const struct regval_list *set, int m)
{
	for (int i = 0; i < n; i++)
		for (int j = 0; j < m; j++)
			if (table[i].addr == set[j].addr)
				table[i].data = set[j].data;
}

static int sensor_flip_idx(struct v4l2_subdev *sd)
{
	struct i2c_client *client = v4l2_get_subdevdata(sd);

	return (client && !strcmp(client->name, SENSOR_NAME_2)) ? 1 : 0;
}

static int sensor_flip_get(struct v4l2_subdev *sd)
{
	int v = sensor_flip_idx(sd) ? flip1 : flip0;

	return ((unsigned int)v > 3) ? 3 : v;
}

static int sensor_get_fmt_mbus_core(struct v4l2_subdev *sd, int *code)
{
	struct sensor_info *info = to_state(sd);

	*code = info->fmt->mbus_code;
	return 0;
}

static int sensor_s_sw_stby(struct v4l2_subdev *sd, int on_off)
{
	int ret;
	data_type rdval;

	ret = sensor_read(sd, 0x0100, &rdval);
	if (ret != 0)
		return ret;

	if (on_off == STBY_ON)
		ret = sensor_write(sd, 0x0100, rdval & 0xfe);
	else
		ret = sensor_write(sd, 0x0100, rdval | 0x01);
	return ret;
}

/*
 * Stuff that knows about the sensor.
 */
static int sensor_power(struct v4l2_subdev *sd, int on)
{
	int ret = 0;

	switch (on) {
	case STBY_ON:
		sensor_dbg("STBY_ON!\n");
		cci_lock(sd);
		ret = sensor_s_sw_stby(sd, STBY_ON);
		if (ret < 0)
			sensor_err("soft stby failed!\n");
		usleep_range(10000, 16350);
		cci_unlock(sd);
		break;
	case STBY_OFF:
		sensor_dbg("STBY_OFF!\n");
		cci_lock(sd);
		usleep_range(10000, 16350);
		ret = sensor_s_sw_stby(sd, STBY_OFF);
		if (ret < 0)
			sensor_err("soft stby off failed!\n");
		cci_unlock(sd);
		break;
	case PWR_ON:
		sensor_dbg("PWR_ON!\n");
		/* Re-arm the power GPIOs first: PWR_OFF below releases them
		 * (set_status 0), and vin_gpio_write to a released pin is a
		 * silent no-op — a second PWR_ON then leaves RESET/PWDN
		 * floating LOW and the sensor dead in reset (bench
		 * 2026-09-17: post-cycle power-ons never re-enumerated). */
		vin_gpio_set_status(sd, PWDN, 1);
		vin_gpio_set_status(sd, RESET, 1);
		vin_gpio_set_status(sd, POWER_EN, 1);
		/* CAMERA2 mux (bench 2026-10-15): TMUX646 OE/ (PL0, vsync slot)
		 * must go LOW and SEL (PD6, mipiswitch slot) LOW = Port A before
		 * MCLK/reset - the MIPI pairs route through the mux and the
		 * generic POWER_EN write is inverted for the active-low OE.
		 * Camera-1 has neither slot mapped: both writes no-op. */
		vin_gpio_set_status(sd, VSYNC, 1);
		vin_gpio_set_status(sd, MIPI_SW, 1);
		vin_gpio_write(sd, VSYNC, CSI_GPIO_LOW);
		vin_gpio_write(sd, MIPI_SW, CSI_GPIO_LOW);
		cci_lock(sd);
		/* XSHUTDN low (hard reset, no I2C), PWDN asserted */
		vin_gpio_write(sd, RESET, CSI_GPIO_LOW);
		vin_gpio_write(sd, PWDN, CSI_GPIO_LOW);
		vin_gpio_write(sd, POWER_EN, CSI_GPIO_HIGH);
		vin_set_pmu_channel(sd, IOVDD, ON);
		vin_set_pmu_channel(sd, DVDD, ON);
		vin_set_pmu_channel(sd, AVDD, ON);
		/* Rails settle (datasheet T6 is a bare minimum; the EVT1-mod
		 * camera-2 path needs 100ms-class stages — bench 2026-09-29). */
		usleep_range(100000, 116350);
		/* MCLK BEFORE reset release: this sensor boots only when EXTCLK
		 * is already running when RESET deasserts — camera-1 (direct
		 * wiring) tolerates reset-then-clock, but camera-2 through the
		 * bench mux board stays dead (bench 2026-09-29: clock-first +
		 * POR => chip answers; driver's reset-first => ID read 0x0).
		 * Set the rate BEFORE enabling the pad as well: enabling first
		 * and re-dividing glitches EXTCLK while the PLL locks
		 * (bench 2026-09-22, mclk_hz=12M probe => read ret -1). */
		vin_set_mclk_freq(sd, MCLK);
		usleep_range(1000, 1635);
		vin_set_mclk(sd, ON);
		usleep_range(50000, 56350);
		vin_gpio_write(sd, RESET, CSI_GPIO_HIGH);
		vin_gpio_write(sd, PWDN, CSI_GPIO_HIGH);
		usleep_range(100000, 116350);
		cci_unlock(sd);
		break;
	case PWR_OFF:
		sensor_dbg("PWR_OFF!\n");
		cci_lock(sd);
		vin_gpio_set_status(sd, PWDN, 1);
		vin_gpio_set_status(sd, RESET, 1);
		vin_gpio_write(sd, RESET, CSI_GPIO_LOW);
		vin_gpio_write(sd, PWDN, CSI_GPIO_LOW);
		vin_set_mclk(sd, OFF);
		vin_set_pmu_channel(sd, AVDD, OFF);
		vin_set_pmu_channel(sd, IOVDD, OFF);
		vin_set_pmu_channel(sd, DVDD, OFF);
		vin_gpio_write(sd, POWER_EN, CSI_GPIO_LOW);
		vin_gpio_write(sd, VSYNC, CSI_GPIO_HIGH); /* mux off */
		vin_gpio_set_status(sd, VSYNC, 0);
		vin_gpio_set_status(sd, RESET, 0);
		vin_gpio_set_status(sd, PWDN, 0);
		vin_gpio_set_status(sd, POWER_EN, 0);
		cci_unlock(sd);
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static int sensor_reset(struct v4l2_subdev *sd, u32 val)
{
	switch (val) {
	case 0:
		vin_gpio_write(sd, RESET, CSI_GPIO_HIGH);
		usleep_range(1000, 1635);
		break;
	case 1:
		vin_gpio_write(sd, RESET, CSI_GPIO_LOW);
		usleep_range(1000, 1635);
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

/* XSHUTDN low resets the chip's I2C block. A write that did not land can
 * leave the chip holding SDA low, and from then on every transfer on the
 * bus fails until it sees a reset; the rail and MCLK are up at this point,
 * so the short timing is enough. */
static void sensor_hard_reset(struct v4l2_subdev *sd)
{
	cci_lock(sd);
	vin_gpio_write(sd, RESET, CSI_GPIO_LOW);
	vin_gpio_write(sd, PWDN, CSI_GPIO_LOW);
	usleep_range(10000, 11635);
	vin_gpio_write(sd, RESET, CSI_GPIO_HIGH);
	vin_gpio_write(sd, PWDN, CSI_GPIO_HIGH);
	usleep_range(100000, 116350);
	cci_unlock(sd);
}

static int sensor_detect(struct v4l2_subdev *sd)
{
	data_type rdval = 0;

	/* bench diagnostics: dump BOTH MCLK CCU gates at the ID read.
	 * camera0/MCSIA rides csi_mclk0 (PA12) -> CCU 0x0C08 (gate BIT31);
	 * 0x0C0C is csi-master1 (camera2-era leftover, NOT this seat). */
	{
		void __iomem *pa = ioremap(0x02000004, 4);
		void __iomem *m0 = ioremap(0x02001C08, 4);
		void __iomem *m1 = ioremap(0x02001C0C, 4);
		if (pa && m0 && m1)
			pr_info("[SCDET] PA_CFG1=0x%x mclk0=0x%x mclk1=0x%x\n",
				readl(pa), readl(m0), readl(m1));
		if (pa) iounmap(pa);
		if (m0) iounmap(m0);
		if (m1) iounmap(m1);
	}
	sensor_read(sd, 0x3107, &rdval);
	sensor_print("sc1220iot id:0x3107 = 0x%x\n", rdval);
	if (rdval != 0xd5)
		return -ENODEV;
	sensor_read(sd, 0x3108, &rdval);
	sensor_print("sc1220iot id:0x3108 = 0x%x\n", rdval);
	if (rdval != 0x9e)
		return -ENODEV;

	return 0;
}

static int sensor_init(struct v4l2_subdev *sd, u32 val)
{
	int ret;
	struct sensor_info *info = to_state(sd);

	sensor_dbg("sensor_init\n");

	/* Make sure it is a target sensor. Retry: the camera-2 seat (through
	 * the PY32 forward bus + TMUX646 adapter path, bench 2026-11-10)
	 * ACKs late after power-on — one immediate read returns 0xff while
	 * the sensor answers a second later. Three spaced retries keep
	 * camera-1 (answers on try 1) unchanged. Kept SHORT on purpose:
	 * single-camera boards (glasses) have no camera-2 at all and would
	 * pay every retry at every boot; the runtime s_input path re-detects
	 * anyway. */
	{
		int try;
		for (try = 0; try < 3; try++) {
			ret = sensor_detect(sd);
			if (!ret)
				break;
			if (try < 2)
				usleep_range(300000, 316350);
		}
	}
	if (ret) {
		sensor_err("chip found is not an target chip or I2C dead.\n");
		return ret;
	}

	info->focus_status = 0;
	info->low_speed = 0;
	info->width = 4000;
	info->height = 3000;
	info->hflip = 0;
	info->vflip = 0;
	info->gain = 0;
	info->exp = 0;

	info->tpf.numerator = 1;
	info->tpf.denominator = SENSOR_FRAME_RATE;

	return 0;
}

static long sensor_ioctl(struct v4l2_subdev *sd, unsigned int cmd, void *arg)
{
	int ret = 0;
	struct sensor_info *info = to_state(sd);

	switch (cmd) {
	case GET_CURRENT_WIN_CFG:
		if (info->current_wins != NULL) {
			memcpy(arg, info->current_wins,
			       sizeof(*info->current_wins));
			ret = 0;
		} else {
			sensor_err("empty wins!\n");
			ret = -1;
		}
		break;
	case SET_FPS:
		ret = 0;
		break;
	case VIDIOC_VIN_SENSOR_EXP_GAIN:
		ret = sensor_s_exp_gain(sd, (struct sensor_exp_gain *)arg);
		break;
	case VIDIOC_VIN_SENSOR_SET_FPS:
		ret = sensor_s_fps(sd, (struct sensor_fps *)arg);
		break;
	case VIDIOC_VIN_SENSOR_CFG_REQ:
		sensor_cfg_req(sd, (struct sensor_config *)arg);
		break;
	case VIDIOC_VIN_GET_SENSOR_CODE:
		sensor_get_fmt_mbus_core(sd, (int *)arg);
		break;
	default:
		return -EINVAL;
	}
	return ret;
}

/*
 * Store information about the video data format.
 */
/* Raw Bayer formats indexed by CODE (flip_code), so the phase reported to
 * the pipeline can be switched from userspace while the orientation is
 * fixed. A wrong family comes out magenta (the AWB collapses the green
 * gain on wrongly demosaiced data), so the family per orientation and
 * companion set was read off the bench, not off the datasheet. */
enum { CODE_BGGR, CODE_GBRG, CODE_GRBG, CODE_RGGB };
static struct sensor_format_struct sensor_formats[] = {
	{ .desc = "Raw RGB Bayer BGGR10", .mbus_code = MEDIA_BUS_FMT_SBGGR10_1X10,
	  .regs = sensor_fmt_raw, .regs_size = ARRAY_SIZE(sensor_fmt_raw), .bpp = 1 },
	{ .desc = "Raw RGB Bayer GBRG10", .mbus_code = MEDIA_BUS_FMT_SGBRG10_1X10,
	  .regs = sensor_fmt_raw, .regs_size = ARRAY_SIZE(sensor_fmt_raw), .bpp = 1 },
	{ .desc = "Raw RGB Bayer GRBG10", .mbus_code = MEDIA_BUS_FMT_SGRBG10_1X10,
	  .regs = sensor_fmt_raw, .regs_size = ARRAY_SIZE(sensor_fmt_raw), .bpp = 1 },
	{ .desc = "Raw RGB Bayer RGGB10", .mbus_code = MEDIA_BUS_FMT_SRGGB10_1X10,
	  .regs = sensor_fmt_raw, .regs_size = ARRAY_SIZE(sensor_fmt_raw), .bpp = 1 },
};
/* per orientation (none / mirror / flip / both), with flip_comp = 1.
 * 0x66 = RGGB is the production truth; the sensor's mirror is a plain
 * column reversal of the output pattern, so 0x60 (0x66 un-mirrored) is
 * GRBG. For the flip-off directions (flip-on set) the owner saw 0x06 wrong
 * with GRBG (12-03, red looked wrong) → GBRG, and 0x00 = 0x06 un-mirrored
 * → BGGR (the datasheet's "normal mode puts B at (0,0)"). The other
 * member of each family is the R/B-swapped one. flip_code overrides the
 * table for bench sweeps — it is read when flip0/flip1 (or the probe)
 * applies an orientation, so write it BEFORE flip0. */
static const int sensor_flip_code[4] = { CODE_BGGR, CODE_GBRG, CODE_GRBG, CODE_RGGB };
static int flip_code = -1;              /* override: 0 BGGR 1 GBRG 2 GRBG 3 RGGB */
module_param(flip_code, int, 0644);

/* Window start offsets for the bench: the FAE window starts at odd x/y
 * (0x3205 = 0xdf, 0x3207 = 0xef); with 2x2 binning the start parity may
 * have to match the readout direction, which is what the zigzag of the
 * non-production directions looks like. win_dx / win_dy are added to the
 * two table entries at every stream-on (-2..2). */
#define WIN_X0 0xdf
#define WIN_Y0 0xef
static int win_dx, win_dy;
module_param(win_dx, int, 0644);
module_param(win_dy, int, 0644);

#define N_FMTS ARRAY_SIZE(sensor_formats)

/* The vin core's format walk ends in the sensor's set_fmt with a code the
 * sensor does not list (the node's YUV code), and sensor_try_format then
 * snaps info->fmt to fmt_pt[0]; the ISP server takes the Bayer order from
 * info->fmt (sensor_cfg_req). So the enumeration list must hold exactly the
 * orientation's entry: fmt_pt[0] is then right whichever path runs. */
static void sensor_flip_apply(struct sensor_info *info, int idx)
{
	int v = idx ? flip1 : flip0;
	int code = (flip_code >= 0 && flip_code <= 3) ? flip_code
						   : sensor_flip_code[((unsigned int)v > 3) ? 3 : v];

	info->fmt = &sensor_formats[code];
	info->fmt_pt = info->fmt;
	info->fmt_num = 1;
}

static int param_set_flip(const char *val, const struct kernel_param *kp, int idx)
{
	int ret = param_set_int(val, kp);

	if (ret == 0 && flip_info[idx])
		sensor_flip_apply(flip_info[idx], idx);
	return ret;
}
static int param_set_flip0(const char *val, const struct kernel_param *kp)
{
	return param_set_flip(val, kp, 0);
}
static int param_set_flip1(const char *val, const struct kernel_param *kp)
{
	return param_set_flip(val, kp, 1);
}
static const struct kernel_param_ops param_ops_flip0 = { .set = param_set_flip0, .get = param_get_int };
static const struct kernel_param_ops param_ops_flip1 = { .set = param_set_flip1, .get = param_get_int };
module_param_cb(flip0, &param_ops_flip0, &flip0, 0644);
module_param_cb(flip1, &param_ops_flip1, &flip1, 0644);
static const struct kernel_param_ops param_ops_flip_ro = { .get = param_get_int };
module_param_cb(flip0_base, &param_ops_flip_ro, &flip0_base, 0444);
module_param_cb(flip1_base, &param_ops_flip_ro, &flip1_base, 0444);

/* the starting orientation of camera idx: the FAE table's own readout
 * (3) turned by the mounting the device tree describes */
static int flip_start(int idx)
{
	return 3 ^ (sensor_mount_rotation(idx) == 180 ? 3 : 0);
}

/*
 * Window sizes. PLACEHOLDER ONLY: the timing values below are nominal
 * and the entry carries no register settings, so streaming produces
 * nothing. The SC1220IOT needs vendor (FAE) initialization settings
 * for any real mode — the datasheet documents the frame-rate
 * registers (VTS {0x326d,0x320e,0x320f}) but not the PLL/table.
 */
static struct sensor_win_size sensor_win_sizes[] = {
	{
		.width = 2000,		/* V2H2-binned full FOV */
		.height = 1488,	/* 93×16 — VIN_ALIGN_HEIGHT=16; 1500 is NOT
					 * 16-aligned and the VIN driver's roundup to
					 * 1504 left a 4-line garbage band that
					 * mismatched the sensor's real output
					 * (isp height error / geometry transient,
					 * bench 2026-11-13). Crop 12 lines. */
		.hoffset = 0,
		.voffset = 0,
		.hts = 3200,		/* {0x320c,0x320d} = 0x0320 = 800, x4 FIFO units */
		.vts = 1686,		/* {0x320e,0x320f} = 0x0696 (FAE 576M profile) */
		.pclk = 161856000,	/* 3200 x 1686 x 30 */
		.mipi_bps = 576 * 1000 * 1000,	/* per-lane rate (FAE 576M profile) */
		/* No top_clk/isp_clk here: on rv64 the runtime clk_set_rate
		 * silently fails, so DTS csi_top is the single clock source.
		 * The old 900M value was a 1440M-era leftover (misleading).
		 * DTS csi_top=378M is the FAE-verified value for 576M.
		 * bench 2026-11-16. */
		.fps_fixed = 30,
		.bin_factor = 2,	/* V2H2 binned full FOV */
		.intg_min = 1 << 4,
		.intg_max = 1518 << 4,	/* 30.00ms = 3x 50Hz half-period, < VTS 1686 */
		.gain_min = 1 << 4,
		.gain_max = 128 << 4,
		.regs = sensor_2000x1500_bin_regs,
		.regs_size = ARRAY_SIZE(sensor_2000x1500_bin_regs),
		.set_size = sc1220iot_sensor_vts_update,
	},
	{
		/* 1080p window of the V2H2 mode: shared table + window override */
		.width = 1920,
		.height = 1080,
		.hoffset = 0,
		.voffset = 0,
		.hts = 3200,	/* same readout engine as full FOV — crop only */
		.vts = 1686,	/* wrong VTS (4166) made AE expose past real VTS
				 * → frame stretch → 12fps (bench 2026-10-30) */
		.pclk = 161856000,
		.mipi_bps = 576 * 1000 * 1000,	/* FAE 576M */
		.fps_fixed = 30,
		.bin_factor = 2,
		.intg_min = 1 << 4,
		.intg_max = 1518 << 4,
		.gain_min = 1 << 4,
		.gain_max = 128 << 4,
		.regs = sensor_2000x1500_bin_regs,
		.regs_size = ARRAY_SIZE(sensor_2000x1500_bin_regs),
		.set_size = sc1220iot_win_1080p,
	},
	{
		/* 720p window of the V2H2 mode */
		.width = 1280,
		.height = 720,
		.hoffset = 0,
		.voffset = 0,
		.hts = 3200,	/* same readout engine as full FOV — crop only */
		.vts = 1686,	/* wrong VTS (4166) made AE expose past real VTS
				 * → frame stretch → 12fps (bench 2026-10-30) */
		.pclk = 161856000,
		.mipi_bps = 576 * 1000 * 1000,	/* FAE 576M */
		.fps_fixed = 30,
		.bin_factor = 2,
		.intg_min = 1 << 4,
		.intg_max = 1518 << 4,
		.gain_min = 1 << 4,
		.gain_max = 128 << 4,
		.regs = sensor_2000x1500_bin_regs,
		.regs_size = ARRAY_SIZE(sensor_2000x1500_bin_regs),
		.set_size = sc1220iot_win_720p,
	},
};
#define N_WIN_SIZES (ARRAY_SIZE(sensor_win_sizes))

/*
 * Win-selection wrapper: with force_win pinned, rewrite the negotiated
 * format to the pinned win so the sensor stays there regardless of the
 * requested output size — the VIN scaler then downscales (e.g. sensor
 * 1920x1080 win + 1280x720 request = full-1080p-window FOV at 720p).
 */
static int sc1220iot_set_fmt(struct v4l2_subdev *sd,
			     struct v4l2_subdev_state *cfg,
			     struct v4l2_subdev_format *fmt)
{
	if (force_win >= 0 && force_win < N_WIN_SIZES) {
		struct sensor_win_size *w = &sensor_win_sizes[force_win];
		unsigned int rw = fmt->format.width, rh = fmt->format.height;

		/* pin the sensor to this win; smaller sane requests ride the
		 * framework's VIPP shrink path (camera_cfg.h vipp_wshrink/
		 * hshrink -> __vin_set_fmt programs the scaler) so the ISP
		 * DOWNSCALES instead of cropping. Requested size arrives
		 * here before we overwrite it. */
		fmt->format.width = w->width;
		fmt->format.height = w->height;
		w->width_input = w->width;
		w->height_input = w->height;
		w->vipp_hoff = 0;
		w->vipp_voff = 0;
		w->vipp_w = w->width;
		w->vipp_h = w->height;
		if (rw >= 64 && rh >= 64 && rw <= w->width && rh <= w->height &&
		    (rw != w->width || rh != w->height)) {
			w->vipp_wshrink = rw;
			w->vipp_hshrink = rh;
		} else {
			w->vipp_wshrink = 0;
			w->vipp_hshrink = 0;
		}
	}
	return sensor_set_fmt(sd, cfg, fmt);
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 1, 0)
static int sensor_g_mbus_config(struct v4l2_subdev *sd, unsigned int pad,
				struct v4l2_mbus_config *cfg)
{
	cfg->type = V4L2_MBUS_CSI2_DPHY;
	cfg->bus.mipi_csi2.num_data_lanes = 0 | V4L2_MBUS_CSI2_2_LANE |
		V4L2_MBUS_CSI2_CHANNEL_0;
	return 0;
}
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(5, 10, 0)
static int sensor_g_mbus_config(struct v4l2_subdev *sd, unsigned int pad,
				struct v4l2_mbus_config *cfg)
{
	cfg->type  = V4L2_MBUS_CSI2_DPHY;
	cfg->flags = 0 | V4L2_MBUS_CSI2_2_LANE | V4L2_MBUS_CSI2_CHANNEL_0;
	return 0;
}
#else
static int sensor_g_mbus_config(struct v4l2_subdev *sd,
				struct v4l2_mbus_config *cfg)
{
	cfg->type  = V4L2_MBUS_CSI2_DPHY;
	cfg->flags = 0 | V4L2_MBUS_CSI2_2_LANE | V4L2_MBUS_CSI2_CHANNEL_0;
	return 0;
}
#endif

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
		return sensor_s_gain(sd, ctrl->val, NULL, NULL);
	case V4L2_CID_EXPOSURE:
		return sensor_s_exp(sd, ctrl->val, 0, NULL);
	}
	return -EINVAL;
}

/* sensor_try_ctrl: use the sensor_helper.c implementation
 * (EXPORT_SYMBOL_GPL) — defining our own breaks built-in (=y) linking
 * with a multiple-definition error. */

static int sensor_reg_init(struct sensor_info *info)
{
	int ret;
	struct v4l2_subdev *sd = &info->sd;
	struct sensor_format_struct *sensor_fmt = info->fmt;
	struct sensor_win_size *wsize = info->current_wins;

	ret = sensor_write_array(sd, sensor_default_regs,
				 ARRAY_SIZE(sensor_default_regs));
	if (ret < 0) {
		sensor_err("write sensor_default_regs error\n");
		return ret;
	}

	sensor_dbg("sensor_reg_init\n");

	sensor_write_array(sd, sensor_fmt->regs, sensor_fmt->regs_size);

	if (wsize->regs)
		sensor_write_array(sd, wsize->regs, wsize->regs_size);

	if (wsize->set_size)
		wsize->set_size(sd);

	/* self-verification: read back the window/timing registers so the
	 * actual sensor mode is on record (binning/crop questions settled
	 * by data, not assumption) */
	{
		data_type r[8] = {0};
		sensor_read(sd, 0x3208, &r[0]); sensor_read(sd, 0x3209, &r[1]);
		sensor_read(sd, 0x320a, &r[2]); sensor_read(sd, 0x320b, &r[3]);
		sensor_read(sd, 0x320c, &r[4]); sensor_read(sd, 0x320d, &r[5]);
		sensor_read(sd, 0x320e, &r[6]); sensor_read(sd, 0x320f, &r[7]);
		{
			data_type x[6] = {0};
			sensor_read(sd, 0x3e00, &x[0]); sensor_read(sd, 0x3e01, &x[1]);
			sensor_read(sd, 0x3e02, &x[2]); sensor_read(sd, 0x3e03, &x[3]);
			sensor_read(sd, 0x3e08, &x[4]); sensor_read(sd, 0x3e09, &x[5]);
			sensor_print("sc1220iot live: exp 0x%02x%02x%02x aec=0x%02x gain 0x%02x%02x\n",
				x[0], x[1], x[2], x[3], x[4], x[5]);
		}
		sensor_print("sc1220iot live: win %dx%d hts 0x%02x%02x vts 0x%02x%02x\n",
			((r[0] & 0x3f) << 8) | r[1], ((r[2] & 0x1f) << 8) | r[3],
			r[4], r[5], r[6], r[7]);
		{
			/* PLL/mipi regs — the FAE table's final values are
			 * 36e9=0c 36ea=2b 36eb=1e 36ec=cb 36ed=18,
			 * 37f9=0f 37fa=18 37fb=e7 37fc=94 37fd=04,
			 * 3018=3a 301f=02; a partial PLL apply shows here */
			data_type p[12] = {0};
			sensor_read(sd, 0x36e8, &p[0]); sensor_read(sd, 0x36e9, &p[1]);
			sensor_read(sd, 0x36ea, &p[2]); sensor_read(sd, 0x36eb, &p[3]);
			sensor_read(sd, 0x36ec, &p[4]); sensor_read(sd, 0x36ed, &p[5]);
			sensor_read(sd, 0x37f9, &p[6]); sensor_read(sd, 0x37fa, &p[7]);
			sensor_read(sd, 0x37fb, &p[8]); sensor_read(sd, 0x37fc, &p[9]);
			sensor_read(sd, 0x37fd, &p[10]); sensor_read(sd, 0x3018, &p[11]);
			sensor_print("sc1220iot live: pll 36e8..ed %02x %02x %02x %02x %02x %02x | 37f9..fd %02x %02x %02x %02x %02x | 3018 %02x\n",
				p[0], p[1], p[2], p[3], p[4], p[5],
				p[6], p[7], p[8], p[9], p[10], p[11]);
		}
		{
			/* auto-frame-drop diagnostics (datasheet 2.6):
			 * effective VTS after drop = {0x32e8..0x32eb},
			 * extra drop rows = 0x3229, frame counter
			 * {0x4868,0x4869}. If drop is active the effective
			 * VTS >> 0x320e/f — that would explain slow fps. */
			data_type d[8] = {0};
			sensor_read(sd, 0x32e8, &d[0]); sensor_read(sd, 0x32e9, &d[1]);
			sensor_read(sd, 0x32ea, &d[2]); sensor_read(sd, 0x32eb, &d[3]);
			sensor_read(sd, 0x3229, &d[4]);
			sensor_read(sd, 0x4868, &d[5]); sensor_read(sd, 0x4869, &d[6]);
			sensor_read(sd, 0x0100, &d[7]);
			sensor_print("sc1220iot live: autofrm 32e8..eb %02x %02x %02x %02x | 3229 %02x | frmctr 4868/69 %02x%02x | 0100 %02x\n",
				d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]);
		}
	}

	info->width = wsize->width;
	info->height = wsize->height;

	sensor_dbg("s_fmt set width = %d, height = %d\n", wsize->width,
		   wsize->height);

	return 0;
}

static int sensor_s_stream(struct v4l2_subdev *sd, int enable)
{
	struct sensor_info *info = to_state(sd);

	sensor_dbg("%s on = %d, %d*%d fps: %d code: %x\n", __func__, enable,
		   info->current_wins->width, info->current_wins->height,
		   info->current_wins->fps_fixed, info->fmt->mbus_code);

	if (!enable) {
		/*
		 * Proper standby: streaming bit down FIRST. A bare teardown
		 * (no writes) leaves the chip half-streaming and it drops
		 * off I2C until a full POR (bench 2026-09-29: every
		 * stream-off without this bricked SCCB).
		 */
		sensor_write(sd, 0x0100, 0x00);
		sensor_print("%s stream off\n", sd->name);
		return 0;
	}

	sensor_print("%s stream-on begin\n", sd->name);

	/* Write the FAE table ONCE with orientation patched, then set_size
	 * (1080p/720p window override), then 0x0100=1 to start streaming. */
	{
		int ret;
		data_type rdval = 0;

		{
			int fl = sensor_flip_get(sd);
			int flip_on = (sensor_flip_reg[fl] & 0x60) != 0;
			int flip_set = flip_comp == 2 || (flip_comp == 1 && !flip_on);

			table_patch(sensor_2000x1500_bin_regs,
				    ARRAY_SIZE(sensor_2000x1500_bin_regs),
				    (struct regval_list[]){ {0x3221, sensor_flip_reg[fl]} }, 1);
			table_patch(sensor_2000x1500_bin_regs,
				    ARRAY_SIZE(sensor_2000x1500_bin_regs),
				    flip_set ? sensor_flip_on_regs : sensor_flip_off_regs,
				    ARRAY_SIZE(sensor_flip_on_regs));
			{
				struct regval_list win[2] = {
					{0x3205, WIN_X0 + win_dx}, {0x3207, WIN_Y0 + win_dy}
				};

				table_patch(sensor_2000x1500_bin_regs,
					    ARRAY_SIZE(sensor_2000x1500_bin_regs), win, 2);
			}
			sensor_print("%s orientation 0x3221=0x%02x (flip%d, companions %s, win %+d%+d, code %s)\n",
				     sd->name, sensor_flip_reg[fl], fl,
				     flip_set ? "flip-on" : "flip-off",
				     win_dx, win_dy, to_state(sd)->fmt->desc + 15);
		}

		/* Board 2026-10-10 serial-log proof: the FIRST read after stream-on
		 * flakes on I2C (MIPI switching noise) while an adjacent debug
		 * read one line earlier sees the correct 0x1e — a transient read
		 * failure, not a real PLL problem; the false failure aborted the
		 * pipeline, whose ROLLBACK path then Oopsed the kernel. And right
		 * after PWR_ON the sensor now and then holds SDA low for its first
		 * writes ("twi bus barrier failed"): nothing lands, 36ea stays 0
		 * and nothing reaches the PHY (bench 2026-12-15: the first cam0
		 * start after boot). Everything here is re-written whole, so a
		 * failed write and a failed verify get the same retries, each
		 * after a hard reset of the chip; only a persistent failure is
		 * real. */
		for (int attempt = 0; ; attempt++) {
			ret = sensor_reg_init(info);
			if (!ret)
				ret = sensor_write(sd, 0x0100, 0x01);
			rdval = 0;
			if (!ret) {
				for (int vt = 0; vt < 5; vt++) {
					if (sensor_read(sd, 0x36ea, &rdval) == 0 &&
					    rdval == (bench_pll_ea & 0xff))
						break;
					usleep_range(10000, 15000);
				}
				if (rdval != (bench_pll_ea & 0xff))
					ret = -EIO;
			}
			if (!ret || attempt >= 2)
				break;
			sensor_print("%s stream-on init failed (%d, 36ea=0x%x), resetting the chip and retrying\n",
				     sd->name, ret, rdval);
			sensor_hard_reset(sd);
		}
		if (ret) {
			sensor_err("PLL check failed: 36ea=0x%x (want 0x%x), stream-on aborted\n",
				   rdval, bench_pll_ea & 0xff);
			return ret;
		}
		/*
		 * FSYNC pad as OUTPUT: the sensor is master (0x3222 bit[0]=0,
		 * default); register 0x300a bit[2]=1 makes the FSYNC pin drive
		 * the frame-sync pulse (30 Hz at 30fps). This feeds
		 * CSI0_FSYNC -> IMU DEN/INT2 for hardware camera-IMU sync.
		 * Datasheet §2 Table 2-11 + "FSYNC OEN" 16'h300a[2] (bench
		 * 2026-10-26; default 0x20 keeps the pad in Hi-Z input).
		 */
		if (fsync_out) {
			ret = sensor_write(sd, 0x300a, 0x24);
			if (ret < 0)
				sensor_err("FSYNC OEN write failed (XVS stays Hi-Z)\n");
			{
				data_type v32 = 0;

				sensor_read(sd, 0x3032, &v32);
				sensor_write(sd, 0x3032, v32 | 0x40);
			}
		}
		/* 0x300a[2] only turns the pad into an OUTPUT — the signal
		 * SOURCE is a separate gate: 0x3032[6]=1 selects "FSYNC
		 * outputs Vref pulse" (datasheet §2.4 sync table). Without
		 * it the pad drives a static level and no pulse appears on
		 * CSI0_FSYNC (board-verified 2026-11-10: 0x300a alone =
		 * silence; +0x3032=0x64 -> 30.7 Hz on the V881 PL2
		 * observer, stream unaffected). */
		sensor_print("%s stream on (36ea=0x%x profile verified)\n",
			     sd->name, bench_pll_ea & 0xff);
	}
	return 0;
}

/* ----------------------------------------------------------------------- */

static const struct v4l2_ctrl_ops sensor_ctrl_ops = {
	.g_volatile_ctrl = sensor_g_ctrl,
	.s_ctrl = sensor_s_ctrl,
	.try_ctrl = sensor_try_ctrl,
};

static const struct v4l2_subdev_core_ops sensor_core_ops = {
	.reset = sensor_reset,
	.init = sensor_init,
	.s_power = sensor_power,
	.ioctl = sensor_ioctl,
#if IS_ENABLED(CONFIG_COMPAT)
	.compat_ioctl32 = sensor_compat_ioctl32,
#endif
};

static const struct v4l2_subdev_video_ops sensor_video_ops = {
	.s_stream = sensor_s_stream,
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 10, 0)
	.g_mbus_config = sensor_g_mbus_config,
#endif
};

static const struct v4l2_subdev_pad_ops sensor_pad_ops = {
	.enum_mbus_code = sensor_enum_mbus_code,
	.enum_frame_size = sensor_enum_frame_size,
	.enum_frame_interval = sensor_enum_frame_interval,
	.get_fmt = sensor_get_fmt,
	.set_fmt = sc1220iot_set_fmt,
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 10, 0)
	.get_mbus_config = sensor_g_mbus_config,
#endif
};

static const struct v4l2_subdev_ops sensor_ops = {
	.core = &sensor_core_ops,
	.video = &sensor_video_ops,
	.pad = &sensor_pad_ops,
};

/* ----------------------------------------------------------------------- */
static struct cci_driver cci_drv[] = {
	{
		.name = SENSOR_NAME,
		.addr_width = CCI_BITS_16,
		.data_width = CCI_BITS_8,
	}, {
		.name = SENSOR_NAME_2,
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
				 128 * 1600, 1, 1 * 1600);
	if (ctrl != NULL)
		ctrl->flags |= V4L2_CTRL_FLAG_VOLATILE;
	ctrl = v4l2_ctrl_new_std(handler, ops, V4L2_CID_EXPOSURE, 1,
				 65536 * 16, 1, 1);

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

/* Bench timing overrides: the FAE register table's true PLL output is
 * undocumented; these patch sensor_win_sizes[0] live (sysfs echo, no
 * reload) so we can sweep pclk/mipi_bps/hts until the CSIC DMA stops
 * reporting pixel_miss. */
static struct sensor_win_size *bench_win(void)
{
	return &sensor_win_sizes[0];
}

static unsigned int bench_pclk;
static int param_set_pclk(const char *val, const struct kernel_param *kp)
{
	int ret = param_set_int(val, kp);
	if (ret == 0 && bench_pclk > 0)
		bench_win()->pclk = bench_pclk;
	return ret;
}
static const struct kernel_param_ops param_ops_pclk = {
	.set = param_set_pclk, .get = param_get_int,
};
module_param_cb(pclk, &param_ops_pclk, &bench_pclk, 0644);

static unsigned int bench_mipi_bps;
static int param_set_mipi_bps(const char *val, const struct kernel_param *kp)
{
	int ret = param_set_int(val, kp);
	if (ret == 0 && bench_mipi_bps > 0)
		bench_win()->mipi_bps = bench_mipi_bps;
	return ret;
}
static const struct kernel_param_ops param_ops_mipi_bps = {
	.set = param_set_mipi_bps, .get = param_get_int,
};
module_param_cb(mipi_bps, &param_ops_mipi_bps, &bench_mipi_bps, 0644);

static unsigned int bench_hts;
static int param_set_hts(const char *val, const struct kernel_param *kp)
{
	int ret = param_set_int(val, kp);
	if (ret == 0 && bench_hts > 0)
		bench_win()->hts = bench_hts;
	return ret;
}
static const struct kernel_param_ops param_ops_hts = {
	.set = param_set_hts, .get = param_get_int,
};
module_param_cb(hts, &param_ops_hts, &bench_hts, 0644);

static unsigned int bench_vts;
static int param_set_vts(const char *val, const struct kernel_param *kp)
{
	int ret = param_set_int(val, kp);
	if (ret == 0 && bench_vts > 0)
		bench_win()->vts = bench_vts;
	return ret;
}
static const struct kernel_param_ops param_ops_vts = {
	.set = param_set_vts, .get = param_get_int,
};
module_param_cb(vts, &param_ops_vts, &bench_vts, 0644);

/*
 * Bench register console (sc_cmd): direct register work through the bound
 * subdev's kernel I2C path — userspace i2c-dev is refused EBUSY because
 * this driver holds the 0x10 client. Commands (sysfs echo):
 *   pon | poff            power sequence (uses current mclk_hz)
 *   init                  FAE table body + vendor stream-on tail (pure)
 *   initbench             body + bench overrides + stream-on tail
 *   r <hexaddr>           read reg, result via dmesg "[SCR]"
 *   w <hexaddr> <hexval>  write reg
 */
static struct v4l2_subdev *bench_sd;
static char *bench_sc_cmd_str;
#define STREAMON_TAIL_LEN 8	/* {0x37fc..}..{0x37f9,0x0f} ini tail entries */

static int param_set_sc_cmd(const char *val, const struct kernel_param *kp)
{
	char op[12];
	unsigned int a = 0, b = 0;
	data_type v = 0;
	int n;

	n = sscanf(val, "%11s %x %x", op, &a, &b);
	if (n < 1)
		return -EINVAL;
	if (!bench_sd && strcmp(op, "nop") != 0) {
		pr_err("[SCCMD] no subdev bound yet\n");
		return -ENODEV;
	}

	if (!strcmp(op, "pon")) {
		sensor_power(bench_sd, PWR_ON);
		pr_info("[SCCMD] PWR_ON (mclk %u Hz)\n", mclk_hz);
	} else if (!strcmp(op, "poff")) {
		sensor_power(bench_sd, PWR_OFF);
		pr_info("[SCCMD] PWR_OFF\n");
	} else if (!strcmp(op, "init")) {
		sensor_write_array(bench_sd, sensor_2000x1500_bin_regs,
				   ARRAY_SIZE(sensor_2000x1500_bin_regs));
		pr_info("[SCCMD] FAE table applied (%zu regs)\n",
			ARRAY_SIZE(sensor_2000x1500_bin_regs));
	} else if (!strcmp(op, "r") && n >= 2) {
		int rret = sensor_read(bench_sd, a, &v);

		pr_info("[SCR] %04x = %02x (ret %d)\n", a, v & 0xff, rret);
	} else if (!strcmp(op, "w") && n >= 3) {
		int wret = sensor_write(bench_sd, a, b);

		pr_info("[SCW] %04x <- %02x (ret %d)\n", a, b, wret);
	} else {
		pr_err("[SCCMD] bad cmd: %s\n", val);
		return -EINVAL;
	}
	return param_set_charp(val, kp);
}
static const struct kernel_param_ops param_ops_sc_cmd = {
	.set = param_set_sc_cmd, .get = param_get_charp, .free = param_free_charp,
};
module_param_cb(sc_cmd, &param_ops_sc_cmd, &bench_sc_cmd_str, 0644);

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

	if (sensor_flip_idx(sd) == 0) {
		flip0_base = flip_start(0);
		flip0 = flip0_base;
	} else {
		flip1_base = flip_start(1);
		flip1 = flip1_base;
	}
	sensor_flip_apply(info, sensor_flip_idx(sd));
	flip_info[sensor_flip_idx(sd)] = info;
	info->win_pt = &sensor_win_sizes[0];
	info->win_size_num = N_WIN_SIZES;
	info->sensor_field = V4L2_FIELD_NONE;
	info->combo_mode = CMB_TERMINAL_RES | CMB_PHYA_OFFSET3 | MIPI_NORMAL_MODE;
	info->stream_seq = MIPI_BEFORE_SENSOR;
	info->af_first_flag = 1;
	info->exp = 0;
	info->gain = 0;

	bench_sd = sd;	/* sc_cmd bench console target */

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

static const struct i2c_device_id sensor_id_2[] = {
	{SENSOR_NAME_2, 0},
	{}
};

MODULE_DEVICE_TABLE(i2c, sensor_id);
MODULE_DEVICE_TABLE(i2c, sensor_id_2);

static struct i2c_driver sensor_driver[] = {
	{
		.driver = {
			   .owner = THIS_MODULE,
			   .name = SENSOR_NAME,
			   },
		.probe = sensor_probe,
		.remove = sensor_remove,
		.id_table = sensor_id,
	}, {
		.driver = {
			   .owner = THIS_MODULE,
			   .name = SENSOR_NAME_2,
			   },
		.probe = sensor_probe,
		.remove = sensor_remove,
		.id_table = sensor_id_2,
	},
};
/* Bench PLL sweep (2026-09-22): 0x36ea scales the MIPI lane rate AND the
 * system domain together (lowering it halves the output frame); patch the
 * table at insmod so each (ea,eb,ec,ed) combo can be probed by module
 * reload. lane_rate = 2 * 24MHz * ea (empirical, FREQ_CNT-confirmed). */
static unsigned int bench_pll_ea = 0x0c;	/* FAE 576M lane rate (2026-10-16 ini): the camera2
						 * mux+FPC path loses bytes at the 1440M 0x1e;
						 * 576M carries full SI margin at 30fps */
static unsigned int bench_pll_eb = 0x1e;
static unsigned int bench_pll_ec = 0xcb;
static unsigned int bench_pll_ed = 0x18;
static unsigned int bench_out_h = 1488;
static unsigned int bench_mipi_4837 = 0x37;	/* FAE 576M ini value (was 0x16 @1440M) */
static unsigned int bench_mipi_301f = 0x03;
/* this kernel does not export param_ops_uint — use param_set/get_int ops
 * (same pattern as the pclk/hts params below) */
static const struct kernel_param_ops bench_param_ops = {
	.set = param_set_int,
	.get = param_get_int,
};
module_param_cb(bench_pll_ea, &bench_param_ops, &bench_pll_ea, 0444);
module_param_cb(bench_pll_eb, &bench_param_ops, &bench_pll_eb, 0444);
module_param_cb(bench_pll_ec, &bench_param_ops, &bench_pll_ec, 0444);
module_param_cb(bench_pll_ed, &bench_param_ops, &bench_pll_ed, 0444);
module_param_cb(bench_out_h, &bench_param_ops, &bench_out_h, 0444);
module_param_cb(bench_mipi_4837, &bench_param_ops, &bench_mipi_4837, 0444);
module_param_cb(bench_mipi_301f, &bench_param_ops, &bench_mipi_301f, 0444);

static void __init bench_pll_patch(void)
{
	int i;

	for (i = 0; i < (int)ARRAY_SIZE(sensor_2000x1500_bin_regs); i++) {
		switch (sensor_2000x1500_bin_regs[i].addr) {
		case 0x36ea:
			sensor_2000x1500_bin_regs[i].data = bench_pll_ea;
			break;
		case 0x36eb:
			sensor_2000x1500_bin_regs[i].data = bench_pll_eb;
			break;
		case 0x36ec:
			sensor_2000x1500_bin_regs[i].data = bench_pll_ec;
			break;
		case 0x36ed:
			sensor_2000x1500_bin_regs[i].data = bench_pll_ed;
			break;
		case 0x4837:
			sensor_2000x1500_bin_regs[i].data = bench_mipi_4837;
			break;
		case 0x301f:
			sensor_2000x1500_bin_regs[i].data = bench_mipi_301f;
			break;
		}
	}
	sensor_win_sizes[0].height = bench_out_h;
	pr_info("[SCCMD] bench PLL: ea=%02x eb=%02x ec=%02x ed=%02x h=%u\n",
		bench_pll_ea, bench_pll_eb, bench_pll_ec, bench_pll_ed,
		bench_out_h);
}

static __init int init_sensor(void)
{
	int i, ret = 0;

	bench_pll_patch();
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
/* The SDK's sensor drivers register init only, which makes the loaded
 * module [permanent] (unreloadable — bench 2026-09-18: swapping the ko
 * for exposure/gain work needed a full board reboot). Register the exit
 * path so rmmod works when the VIN pipeline is stopped. */
module_exit(exit_sensor);
