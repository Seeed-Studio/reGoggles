/* SPDX-License-Identifier: GPL-2.0 */
/*
 * lsm6dsv.h — LSM6DSVQTR register definitions
 *
 * Register map from 314000021_ST_LSM6DSVQTR_Datasheet.pdf (Rev 3).
 * All registers below are in the MAIN register page — no FUNC_CFG_ACCESS
 * page switching needed (unlike older LSM6DSL/DSM parts).
 */
#ifndef _LSM6DSV_H
#define _LSM6DSV_H

#include <linux/types.h>

/* --- Identity --- */
#define LSM6DSV_WHO_AM_I_REG		0x0F
#define LSM6DSV_WHO_AM_I_VAL		0x70

/* --- Control registers (main page) --- */
/*
 * CTRL1/CTRL2 layout (DSV — NOT the classic LSM6DSL [7:4] ODR + [3:0] FS):
 *   bit7  = 0 (must be 0)
 *   [6:4] = OP_MODE (000 = high-performance mode, default)
 *   [3:0] = ODR
 * Full scale moved out of CTRL1/CTRL2: accel FS_XL[1:0] in CTRL8 (17h),
 * gyro FS_G[3:0] in CTRL6 (15h).
 */
#define LSM6DSV_CTRL1			0x10 /* accel: OP_MODE_XL + ODR_XL */
#define LSM6DSV_CTRL2			0x11 /* gyro: OP_MODE_G + ODR_G */
#define LSM6DSV_CTRL3			0x12 /* BOOT, BDU, IF_INC, SW_RESET */
#define LSM6DSV_CTRL4			0x13
#define LSM6DSV_CTRL5			0x14 /* INT2_IN_LH (DEN polarity) */
#define LSM6DSV_CTRL6			0x15 /* [6:4] LPF1_G_BW + [3:0] FS_G */
#define LSM6DSV_CTRL7			0x16
#define LSM6DSV_CTRL8			0x17 /* [1:0] FS_XL + dual-channel mode */
#define LSM6DSV_CTRL9			0x18 /* accel filters */
#define LSM6DSV_CTRL10			0x19 /* self-test only in DSV */

/* --- CTRL4 bits --- */
#define LSM6DSV_INT2_ON_INT1		BIT(5) /* route INT2 sources to pin 1 */
#define LSM6DSV_DRDY_MASK		BIT(3) /* mask DRDY until filter settle */
#define LSM6DSV_INT2_DRDY_TEMP		BIT(2)
#define LSM6DSV_DRDY_PULSED		BIT(1) /* 1=65µs pulse, 0=latched */
#define LSM6DSV_INT2_IN_LH		BIT(0) /* DEN/FSYNC trigger polarity */

/* --- Interrupt control --- */
#define LSM6DSV_INT1_CTRL		0x0D /* INT1 route: DRDY etc. */
#define LSM6DSV_INT2_CTRL		0x0E /* INT2 route (output mode) */

/* --- Embedded function access --- */
#define LSM6DSV_FUNC_CFG_ACCESS		0x01 /* page switching (NOT needed
						  * for FUNCTIONS_ENABLE/DEN) */

/* --- Advanced function enable (main page!) --- */
#define LSM6DSV_FUNCTIONS_ENABLE	0x50
#define   LSM6DSV_TIMESTAMP_EN		BIT(6)
#define   LSM6DSV_INTERRUPTS_EN		BIT(7)

/* --- DEN (Data Enable / FSYNC input) — main page ---
 * Layout (datasheet table 153): bit7=0 reserved, LVL1/LVL2 = trigger mode
 * select (10 = level-sensitive trigger, 11 = level-sensitive latched),
 * DEN_XL_EN gates accel sampling with DEN, DEN_X/Y/Z stamp the DEN level
 * into the LSB of the chosen axes, DEN_XL_G picks accel(1)/gyro(0) axes.
 */
#define LSM6DSV_DEN			0x51
#define   LSM6DSV_DEN_LVL1_EN		BIT(6) /* level-sensitive trigger */
#define   LSM6DSV_DEN_LVL2_EN		BIT(5) /* level-sensitive latched */
#define   LSM6DSV_DEN_XL_EN		BIT(4) /* gate accel with DEN */
#define   LSM6DSV_DEN_X			BIT(3) /* stamp DEN in X-axis LSB */
#define   LSM6DSV_DEN_Y			BIT(2) /* stamp DEN in Y-axis LSB */
#define   LSM6DSV_DEN_Z			BIT(1) /* stamp DEN in Z-axis LSB */
#define   LSM6DSV_DEN_XL_G		BIT(0) /* 0=gyro axes, 1=accel axes */

/* --- Timestamp (32-bit, 21.75 µs/LSB, read-only) --- */
#define LSM6DSV_TIMESTAMP0		0x40
#define LSM6DSV_TIMESTAMP1		0x41
#define LSM6DSV_TIMESTAMP2		0x42
#define LSM6DSV_TIMESTAMP3		0x43

/* --- Data output registers --- */
#define LSM6DSV_OUT_TEMP_L		0x20
#define LSM6DSV_OUT_TEMP_H		0x21
#define LSM6DSV_OUTX_L_G		0x22
#define LSM6DSV_OUTX_H_G		0x23
#define LSM6DSV_OUTY_L_G		0x24
#define LSM6DSV_OUTY_H_G		0x25
#define LSM6DSV_OUTZ_L_G		0x26
#define LSM6DSV_OUTZ_H_G		0x27
#define LSM6DSV_OUTX_L_A		0x28
#define LSM6DSV_OUTX_H_A		0x29
#define LSM6DSV_OUTY_L_A		0x2A
#define LSM6DSV_OUTY_H_A		0x2B
#define LSM6DSV_OUTZ_L_A		0x2C
#define LSM6DSV_OUTZ_H_A		0x2D

/* --- Status --- */
#define LSM6DSV_STATUS_REG		0x1E
#define   LSM6DSV_XLDA			BIT(0) /* accel data available */
#define   LSM6DSV_GDA			BIT(1) /* gyro data available */

/* --- CTRL1/CTRL2 ODR nibble [3:0] (OP_MODE=000 high-performance) ---
 *
 * The DSV ladder is NOT the classic 12.5/26/52/104/208/416/833 series:
 * 1.875 / 7.5 / 15 / 30 / 60 / 120 / 240 / 480 / 960 Hz. 960 Hz is the
 * top normal-use ODR (1.92k+ exist in high-performance mode only).
 */
#define LSM6DSV_XL_ODR_OFF		0x00
#define LSM6DSV_XL_ODR_1Hz875		0x01 /* low-power mode only */
#define LSM6DSV_XL_ODR_7Hz5		0x02
#define LSM6DSV_XL_ODR_15H		0x03
#define LSM6DSV_XL_ODR_30H		0x04
#define LSM6DSV_XL_ODR_60H		0x05
#define LSM6DSV_XL_ODR_120H		0x06
#define LSM6DSV_XL_ODR_240H		0x07
#define LSM6DSV_XL_ODR_480H		0x08
#define LSM6DSV_XL_ODR_960H		0x09
#define LSM6DSV_XL_ODR_1k92		0x0A /* high-performance only */
#define LSM6DSV_XL_ODR_3k84		0x0B /* high-performance only */
#define LSM6DSV_XL_ODR_7k68		0x0C /* high-performance only */

/* gyro uses the same nibble encoding in CTRL2 (no 1.875 Hz on gyro) */
#define LSM6DSV_G_ODR_OFF		0x00
#define LSM6DSV_G_ODR_7Hz5		0x02
#define LSM6DSV_G_ODR_15H		0x03
#define LSM6DSV_G_ODR_30H		0x04
#define LSM6DSV_G_ODR_60H		0x05
#define LSM6DSV_G_ODR_120H		0x06
#define LSM6DSV_G_ODR_240H		0x07
#define LSM6DSV_G_ODR_480H		0x08
#define LSM6DSV_G_ODR_960H		0x09

/* --- Full-scale selection (FS lives in CTRL6/CTRL8 on DSV) --- */
#define LSM6DSV_CTRL6_FS_G_MASK		0x0F
#define LSM6DSV_FS_G_125DPS		0x00 /* reset default */
#define LSM6DSV_FS_G_250DPS		0x01
#define LSM6DSV_FS_G_500DPS		0x02
#define LSM6DSV_FS_G_1000DPS		0x03
#define LSM6DSV_FS_G_2000DPS		0x04
#define LSM6DSV_CTRL8_FS_XL_MASK	0x03
#define LSM6DSV_FS_XL_2G		0x00 /* reset default */
#define LSM6DSV_FS_XL_4G		0x01
#define LSM6DSV_FS_XL_8G		0x02
#define LSM6DSV_FS_XL_16G		0x03

/* --- CTRL3 bits --- */
#define LSM6DSV_BOOT			BIT(7)
#define LSM6DSV_BDU			BIT(6) /* block data update */
#define LSM6DSV_IF_INC			BIT(2) /* auto-increment for burst */
#define LSM6DSV_SW_RESET		BIT(0)

/* --- Timestamp resolution --- */
#define LSM6DSV_TS_RESOLUTION_NS	21750 /* 21.75 µs per LSB */

/* --- I2C addresses --- */
#define LSM6DSV_I2C_ADDR_SA0_LOW	0x6A /* IMU2 on EVT2 */
#define LSM6DSV_I2C_ADDR_SA0_HIGH	0x6B /* IMU1 on EVT2 */

#endif /* _LSM6DSV_H */
