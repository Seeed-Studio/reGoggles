/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Register map of the PY32 camera-2 bridge as the kernel sees it.
 *
 * The authoritative definition is mcu/py32-i2c-proxy/src/py32_proto.h, which
 * lives outside the kernel tree — keep the values here in sync with it.
 */
#ifndef PY32_I2C_BRIDGE_H
#define PY32_I2C_BRIDGE_H

/* system block: fw 0x50 application and bootloader both answer it */
#define PY32_REG_ID		0x00	/* r  own address (0x11) */
#define PY32_REG_VERSION	0x01	/* r  application version; 0x10 in the bootloader */
#define PY32_REG_BUILD_ID	0x02	/* r  4 bytes LE */
#define PY32_REG_FW_STATE	0x06	/* r  b0 slot A valid, b1 slot B valid, b2 active = B,
					 *    b3 in the bootloader, b4 trial */
#define PY32_REG_STRIKES	0x08	/* r  boots without reaching the healthy point */
#define PY32_REG_RESET_CAUSE	0x09	/* r  RCC_CSR >> 24 */
#define PY32_REG_CMD		0x0a	/* w  0xB0 stay in bootloader, 0x01 confirm, 0x5A rollback */
#define PY32_REG_DIAG		0x10	/* r  6 bytes: rearms berr arlo ovr wd_boots last_run_s */
#define PY32_REG_UID		0x20	/* r  12 bytes: the chip's unique ID as it sits at UID_BASE
					 *    (fw 0x53 on; 0xFF before and in the bootloader) */
#define PY32_REG_LASTPAGE	0xf0	/* r  10 bytes: uptime fwd_ok fwd_err recoveries wr rd
					 *    cause bus_rescue (application) */
#define PY32_REG_RESET		0xfe	/* w  0x5A: plain reset */

#define PY32_BOOT_VERSION	0x10
#define PY32_CMD_STAY_BOOT	0xb0
#define PY32_CMD_CONFIRM	0x01
#define PY32_CMD_ROLLBACK	0x5a
#define PY32_RESET_KEY		0x5a

/* upgrade block: bootloader only */
#define PY32_REG_OTA_STATE	0x50	/* r  0 idle 1 erasing 2 ready 3 verifying 4 done 5 error */
#define PY32_REG_OTA_ERROR	0x51
#define PY32_REG_OTA_OFFSET	0x52	/* r  4 bytes LE */
#define PY32_REG_OTA_SIZE	0x56	/* w  4 bytes LE */
#define PY32_REG_OTA_CMD	0x5a	/* w  1 begin 2 finalize 3 abort 4 activate 5 flash */
#define PY32_REG_OTA_DATA	0x5b	/* w  burst into the page buffer; pointer parks */
#define PY32_REG_OTA_CRC	0x5c	/* w  4 bytes LE */
#define PY32_REG_OTA_BUFLEN	0x60
#define PY32_REG_OTA_TFLASH	0x62	/* r  ms the host stays off the bus after FLASH */
#define PY32_REG_OTA_TERASE	0x63	/* r  ms between polls while erasing */

#define PY32_PAGE_SIZE		128
#define PY32_T_STOP_US		100	/* our silence between two transfers to the MCU */
#define PY32_T_FLASH_MS		4
#define PY32_T_ERASE_MS		10
#define PY32_T_ERASE_ALL_MS	40	/* six sectors, one per MCU main-loop pass */

#define PY32_OTA_ERROR		5
#define PY32_OTA_DONE		4
#define PY32_OTA_READY		2

#define PY32_OTA_CMD_BEGIN	1
#define PY32_OTA_CMD_FINALIZE	2
#define PY32_OTA_CMD_ABORT	3
#define PY32_OTA_CMD_ACTIVATE	4
#define PY32_OTA_CMD_FLASH	5

#endif /* PY32_I2C_BRIDGE_H */
