/* SPDX-License-Identifier: GPL-2.0 */
/*
 * samd21-bridge.h — the subset of the MODULE2 register map this driver uses.
 *
 * The authoritative definition is mcu/samd21-bridge/include/samd21_proto.h,
 * which lives outside the kernel tree, so the kernel build cannot include it
 * directly. Keep the values here in sync with that file (SPEC §8 discipline:
 * a register change updates both).
 */
#ifndef _SAMD21_BRIDGE_H
#define _SAMD21_BRIDGE_H

/* System block */
#define RG_REG_ID		0x00
#define RG_REG_VERSION		0x01
#define RG_REG_BUILD_ID		0x02
#define RG_REG_FW_STATE		0x06
#define RG_REG_BOOT_VERSION	0x07
#define RG_REG_BOOT_COUNT	0x08
#define RG_REG_CONFIG_STATE	0x0B
#define RG_REG_CONFIG_FLAGS	0x0D

/* Hardware block */
#define RG_REG_GPIO_DIR		0x10
#define RG_REG_GPIO_OUT		0x11
#define RG_REG_GPIO_IN		0x12
#define RG_REG_PWM_BASE		0x20
/* Interrupt aggregation (protocol v2.3): all eight expansion GPIOs are EIC
 * sources and PA15 is the aggregate active-low level output to V881 PH6. */
#define RG_REG_INTFWD_RISE	0x13	/* rising-edge enable mask		*/
#define RG_REG_INTFWD_FALL	0x14	/* falling-edge enable mask		*/
#define RG_REG_INTFWD_FIRE	0x15	/* write 1s: manual source bits		*/
#define RG_REG_INTFWD_LEVEL	0x16	/* live pin levels			*/
#define RG_REG_INTFWD_CFG	0x24
#define RG_REG_INTFWD_SRC	0x25	/* sticky pending mask; write 1s clears	*/
#define RG_REG_INTFWD_CNT	0x26	/* 4 bytes LE; write 0x26 clears	*/
#define RG_REG_INTFWD_PULSE	0x2A	/* reserved diagnostic			*/
#define RG_INTFWD_CFG_EN	0x01
#define RG_INTFWD_CFG_ACTLO	0x10
#define RG_INTFWD_PROTO_MIN	0x23
#define RG_REG_ADC_BASE		0x30

/* Downstream I2C forward block (protocol v2.1) */
#define RG_REG_FWD_TGT		0x38
#define RG_REG_FWD_WCNT		0x39
#define RG_REG_FWD_RCNT		0x3A
#define RG_REG_FWD_WBUF		0x3B
#define RG_REG_FWD_GO		0x3C
#define RG_REG_FWD_STAT		0x3D
#define RG_REG_FWD_RESLEN	0x3E
#define RG_REG_FWD_RBUF		0x3F
#define RG_FWD_GO_KEY		0x5A
#define RG_FWD_GO_KEY_PROBE	0x5B	/* arm as scan probe (short bound) */
#define RG_FWD_GO_KEY_COMBINED		0x5C	/* write+repeated START+read */
#define RG_FWD_GO_KEY_COMBINED_PROBE	0x5D	/* combined + short bound */
#define RG_FWD_STAT_BUSY	0x01
#define RG_FWD_STAT_DONE	0x02
#define RG_FWD_STAT_ERR		0x04

#endif /* _SAMD21_BRIDGE_H */