/*
 * samd21_proto.h — reGoggles MODULE2 SAMD21 IO-expander protocol.
 *
 * SINGLE SOURCE OF TRUTH for the wire protocol, the flash layout and the
 * persisted blocks. Included by BOTH firmware images (app and bootloader)
 * so the two can never drift. SPEC.md documents the same facts in prose;
 * a change here MUST be mirrored there (SPEC §8).
 *
 * Header-only on purpose: shared helpers are `static inline` so neither
 * image needs a shared library.
 */
#ifndef SAMD21_PROTO_H
#define SAMD21_PROTO_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>

/* ── Firmware identity ───────────────────────────────────────────────── */
#define RG_APP_PROTO_VERSION   0x23u  /* v2.3: 8-source interrupt aggregator (0x13-0x16, 0x24-0x2A) */
#define RG_BOOT_PROTO_VERSION  0x10u  /* bootloader's own protocol version       */

#ifndef RG_BUILD_ID
#define RG_BUILD_ID 0u                /* injected by the build (git short hash) */
#endif

/* ── I2C addressing ──────────────────────────────────────────────────── */
#define RG_I2C_ADDR_DEFAULT    0x21u  /* factory default AND bootloader address */
#define RG_I2C_ADDR_MIN        0x08u
#define RG_I2C_ADDR_MAX        0x77u

static inline int rg_addr_valid(uint8_t a)
{
	return a >= RG_I2C_ADDR_MIN && a <= RG_I2C_ADDR_MAX;
}

/* ── Register map ────────────────────────────────────────────────────── */
/* 0x00-0x0F  system block   (app + bootloader)                          */
#define RG_REG_ID              0x00u  /* r   = current I2C address         */
#define RG_REG_VERSION         0x01u  /* r   high nibble = major           */
#define RG_REG_BUILD_ID        0x02u  /* r   4 bytes LE (auto-increment)   */
#define RG_REG_FW_STATE        0x06u  /* r   RG_FW_STATE_*                 */
#define RG_REG_BOOT_VERSION    0x07u  /* r   bootloader protocol version   */
#define RG_REG_BOOT_COUNT      0x08u  /* r   boots since last confirm      */
#define RG_REG_CONFIG_ADDR     0x0Au  /* rw  staged address (not applied)  */
#define RG_REG_CONFIG_STATE    0x0Bu  /* r   RG_CFG_STATE_*                */
#define RG_REG_CONFIG_CMD      0x0Cu  /* w   RG_CFG_CMD_*                  */
#define RG_REG_CONFIG_FLAGS    0x0Du  /* r   RG_CFG_FLAG_*                 */
#define RG_REG_DBG_EIC_CFG0    0x09u  /* r   EIC CONFIG[0] byte 0 (diag)  */
#define RG_REG_DBG_EIC_CFG1    0x0Eu  /* r   EIC CONFIG[0] byte 1 (diag)  */
#define RG_REG_DBG_EIC_CFG2    0x0Fu  /* r   EIC CONFIG[0] byte 2 (diag)  */
#define RG_REG_DBG_EIC_CFG3    0x17u  /* r   EIC CONFIG[0] byte 3 (diag)  */
#define RG_REG_DBG_EIC_FLAG    0x1Fu  /* r   EIC INTFLAG low byte (diag)  */

/* Boot-profile staging area (app only, write-only view): the host writes
 * these, then COMMIT persists them. See SPEC §2.3. */
#define RG_REG_BP_ENABLE       0x18u  /* w   1 = apply at startup         */
#define RG_REG_BP_DIR          0x19u  /* w   8-bit direction              */
#define RG_REG_BP_OUT          0x1Au  /* w   8-bit output level           */
#define RG_REG_BP_PWM          0x1Bu  /* w   0x1B-0x1E: four PWM duties   */

/* 0x10-0x3F  hardware block (app only; bootloader answers 0xFF)         */
#define RG_REG_GPIO_DIR        0x10u
#define RG_REG_GPIO_OUT        0x11u
#define RG_REG_GPIO_IN         0x12u
#define RG_REG_PWM_BASE        0x20u  /* 0x20-0x23, duty 0..255           */
/* 0x13-0x16 + 0x24-0x2A interrupt aggregation (app only). All eight
 * expansion GPIOs are EIC inputs (PA16-PA21 = EXTINT0-5, PB22/PB23 =
 * EXTINT6/7). Any accepted edge sets a sticky source bit; PA15 is the
 * aggregate level output (active low) that reaches the V881 on PH6. The
 * host reads INTFWD_SRC to learn which line(s) fired and writes 1s to
 * clear them. */
#define RG_REG_INTFWD_RISE     0x13u  /* rw  8-bit rising-edge enable mask */
#define RG_REG_INTFWD_FALL     0x14u  /* rw  8-bit falling-edge enable mask */
#define RG_REG_INTFWD_FIRE     0x15u  /* w   8-bit manual trigger mask       */
#define RG_REG_INTFWD_LEVEL    0x16u  /* r   8-bit live pin levels           */
#define RG_REG_INTFWD_CFG      0x24u  /* rw  RG_INTFWD_CFG_*                 */
#define RG_REG_INTFWD_SRC      0x25u  /* r   8-bit pending source mask;
                                       *     write 1s to clear those bits     */
#define RG_REG_INTFWD_CNT      0x26u  /* r   32-bit LE total event count
                                       *     (0x26-0x29); write 0x26 clears  */
#define RG_REG_INTFWD_PULSE    0x2Au  /* rw  reserved diagnostic pulse width */
#define RG_INTFWD_CFG_EN       0x01u  /* aggregate all eight lines to PA15  */
#define RG_INTFWD_CFG_ACTLO    0x10u  /* 1 = active low (idle high, default) */
#define RG_INTFWD_PULSE_DEFAULT 10u
#define RG_REG_ADC_BASE        0x30u  /* 0x30-0x37, L/H pairs, 12-bit     */
#define RG_REG_FWD_LINETEST   0x2Bu  /* w   0xA5 = line drill: re-mux PA08/09
                                       *    to GPIO and square-wave BOTH lines
                                       *    100 ms low / 100 ms high, 50 cycles
                                       *    (~10 s) — master-drive proof on the
                                       *    LA, host-visible via LINES polling */
#define RG_REG_FWD_BUSREC     0x2Cu  /* w   0xA5 = GPIO bus-clear: the slave
                                       *    ISR re-muxes PA08/09 to GPIO and
                                       *    pulses SCL low up to 9 times —
                                       *    unwedges a stretching/dead device
                                       *    AND the wedged engine (the main
                                       *    loop's pending byte then completes
                                       *    and its wait exits) */
#define RG_FWD_BUSREC_KEY     0xA5u
#define RG_FWD_LINETEST_KEY   0xA5u
#define RG_REG_FWD_LINES      0x2Fu
#define RG_REG_FWD_IRQLO      0x2Eu  /* r   SERCOM2 IRQ counter low byte  */
#define RG_REG_FWD_SELFTEST   0x2Du  /* r   SERCOM0 self-test diagnostic:
                                       *    bit0: CTRLA.ENABLE readback
                                       *    bit1: STATUS.BUSSTATE!=UNKNOWN
                                       *    bit2: INTFLAG.MB after ADDR write */  /* r   bit0=SDA(PA08) bit1=SCL(PA09)
                                       *    live pad levels — pull-up /
                                       *    wiring diagnostics           */

/* 0x38-0x3F  downstream I2C forward (app only). The host stages a transfer
 * and the app runs it on the SERCOM2 master (PA08/PA09 -> J9) from the main
 * loop — never the upstream slave ISR. One GO = a write phase then a read
 * phase; the phases are separated by a STOP (0x5A/0x5B) or joined by a
 * repeated START (0x5C/0x5D, combined) (SPEC §4.5). */
#define RG_REG_FWD_TGT        0x38u  /* w   7-bit downstream address     */
#define RG_REG_FWD_WCNT       0x39u  /* w   staged write byte count      */
#define RG_REG_FWD_RCNT       0x3Au  /* w   requested read byte count    */
#define RG_REG_FWD_WBUF       0x3Bu  /* w   burst sink: fills the stage  */
#define RG_REG_FWD_GO         0x3Cu  /* w   0x5A/0x5B = separate phases,
                                       *    0x5C/0x5D = combined (repeated
                                       *    START); 0x5B/0x5D = scan probe
                                       *    (short timeout)                */
#define RG_REG_FWD_STAT       0x3Du  /* r   RG_FWD_STAT_*                */
#define RG_REG_FWD_RESLEN     0x3Eu  /* r   bytes in the read FIFO       */
#define RG_REG_FWD_RBUF       0x3Fu  /* r   read FIFO; the read pointer
                                       *    PARKS here, so a burst read
                                       *    drains consecutive bytes    */
#define RG_FWD_GO_KEY         0x5Au
/* Scan-probe arm key: the same mailbox transaction, but the engine bounds
 * it by SAMD21_FWD_PROBE_TIMEOUT_MS instead of the normal device budget.
 * i2cdetect's probes are address-only shapes; a broken address comparator
 * (SI1151) can spuriously ACK arbitrary addresses and then never drive
 * the data phase. Waiting the full normal bound per address made a scan
 * take minutes; a probe is allowed to fail fast — presence semantics are
 * unchanged (no data before the probe bound = reported absent). */
#define RG_FWD_GO_KEY_PROBE   0x5Bu
/* Combined-transaction arm keys: the write phase is followed by a
 * repeated START instead of a STOP, so write-pointer + read is ONE bus
 * transaction (the standard I2C register-read shape; the BMP280 requires
 * it). 0x5D is the combined scan probe with the short bound. */
#define RG_FWD_GO_KEY_COMBINED       0x5Cu
#define RG_FWD_GO_KEY_COMBINED_PROBE 0x5Du
#define RG_FWD_STAT_BUSY      0x01u
#define RG_FWD_STAT_DONE      0x02u
#define RG_FWD_STAT_ERR       0x04u  /* NACK / bus error / short read    */
#define RG_FWD_MAX_XFER       31u    /* per-phase payload cap            */

/* 0x40-0x6F  bootloader / OTA block                                     */
#define RG_REG_OTA_STATE       0x40u  /* r   RG_OTA_STATE_*               */
#define RG_REG_OTA_TARGET      0x41u  /* rw  slot being written           */
#define RG_REG_OTA_SLOT_STAT   0x42u  /* r   RG_SLOT_*                    */
#define RG_REG_OTA_ERROR       0x43u  /* r   RG_OTA_ERR_*                 */
#define RG_REG_OTA_OFFSET      0x44u  /* rw  4 bytes LE                   */
#define RG_REG_OTA_SIZE        0x48u  /* rw  4 bytes LE                   */
#define RG_REG_OTA_CMD         0x50u  /* w   RG_OTA_CMD_*                 */
#define RG_REG_OTA_DATA        0x51u  /* w   burst: consumes rest of write*/
#define RG_REG_OTA_CRC32       0x52u  /* r   4 bytes LE, running CRC32    */
#define RG_REG_OTA_CRC_EXPECT  0x54u  /* rw  4 bytes LE, expected CRC32   */
#define RG_REG_REBOOT_CMD      0x53u  /* w   RG_REBOOT_*                  */

/* 0x70-0x7F  identity / factory                                         */
#define RG_REG_SERIAL          0x70u  /* r   16 bytes (0x70-0x7F): SAMD21 128-bit
                                       *    serial number (fixed at manufacture) */
#define RG_REG_HW_REV          0x80u  /* r   moved from 0x78 to free the full UUID
                                       *    block; unimplemented, reads 0xFF      */

/* ── RG_REG_FW_STATE bits ────────────────────────────────────────────── */
#define RG_FW_STATE_SLOT_A_OK  0x01u
#define RG_FW_STATE_SLOT_B_OK  0x02u
#define RG_FW_STATE_ACTIVE_B   0x04u
#define RG_FW_STATE_IN_BOOT    0x08u

/* ── RG_REG_CONFIG_STATE values ──────────────────────────────────────── */
#define RG_CFG_STATE_DEFAULT    0x00u
#define RG_CFG_STATE_CONFIGURED 0x01u
#define RG_CFG_STATE_PROBATION  0x02u

/* ── RG_REG_CONFIG_FLAGS bits ────────────────────────────────────────── */
#define RG_CFG_FLAG_STAY_BOOT  0x01u
#define RG_CFG_FLAG_PROBATION  0x02u  /* address not yet confirmed by a call */
#define RG_CFG_FLAG_BP_ENABLE  0x04u  /* apply the boot profile at startup   */

/* ── RG_REG_CONFIG_CMD opcodes (two-phase) ───────────────────────────── */
#define RG_CFG_CMD_STAGE       0x01u  /* stage RG_REG_CONFIG_ADDR          */
#define RG_CFG_CMD_COMMIT      0xA5u  /* persist + apply + reset           */
#define RG_CFG_CMD_ABORT       0x5Au  /* discard staged value              */
#define RG_CFG_CMD_CLEAR       0xC3u  /* back to factory default + reset   */

/* ── RG_REG_REBOOT_CMD opcodes ───────────────────────────────────────── */
#define RG_REBOOT_STAY_BOOT    0xB0u
#define RG_REBOOT_BOOT_APP     0xB1u

/* ── OTA ─────────────────────────────────────────────────────────────── */
#define RG_SLOT_A              0x00u
#define RG_SLOT_B              0x01u

#define RG_SLOT_A_OK           0x01u
#define RG_SLOT_B_OK           0x02u
#define RG_SLOT_ACTIVE_B       0x04u

#define RG_OTA_STATE_IDLE      0x00u
#define RG_OTA_STATE_ERASING   0x01u
#define RG_OTA_STATE_WRITING   0x02u
#define RG_OTA_STATE_VERIFYING 0x03u
#define RG_OTA_STATE_DONE      0x04u
#define RG_OTA_STATE_ERROR     0x05u

#define RG_OTA_CMD_BEGIN       0x01u
#define RG_OTA_CMD_FINALIZE    0x02u
#define RG_OTA_CMD_ABORT       0x03u
#define RG_OTA_CMD_ACTIVATE    0x04u

#define RG_OTA_ERR_NONE        0x00u
#define RG_OTA_ERR_NO_SESSION  0x01u
#define RG_OTA_ERR_BAD_SLOT    0x02u
#define RG_OTA_ERR_OFFSET      0x03u
#define RG_OTA_ERR_CRC         0x04u
#define RG_OTA_ERR_FLASH       0x05u
#define RG_OTA_ERR_SIZE        0x06u

/* ── Flash layout (256 KB part) ──────────────────────────────────────── */
/* BOOTPROT is deliberately left UNPROGRAMMED for now: the bootloader stays
 * rewritable, so a bad bootloader is recoverable over SWD until the fuse is
 * set at production time. See SPEC §6.4. */
#define RG_FLASH_SIZE          0x00040000u
#define RG_BOOT_BASE           0x00000000u
#define RG_BOOT_SIZE           (24u * 1024u)      /* 0x0000-0x5FFF */
#define RG_SLOT_A_BASE         0x00006000u
#define RG_SLOT_B_BASE         0x00020000u
#define RG_SLOT_SIZE           (104u * 1024u)     /* A: 0x6000 len 0x1A000 */

/* SAMD21 flash geometry (NVMCTRL + uf2-samdx1): page = 64 B, row = 4
 * pages = 256 B, and a row is the erase unit. The two persisted blocks
 * therefore live in separate rows. */
#define RG_CFG_FLASH_ADDR      0x0003C000u
#define RG_META_FLASH_ADDR     0x0003C400u
#define RG_FLASH_PAGE_SIZE     64u
#define RG_FLASH_ROW_SIZE      256u
#define RG_NV_PAGE_SIZE        256u   /* one erase row */

static inline uint32_t rg_slot_base(uint8_t slot)
{
	return slot == RG_SLOT_B ? RG_SLOT_B_BASE : RG_SLOT_A_BASE;
}

/* ── Boot profile (part of the persisted config) ─────────────────────── */
/* Applied at startup BEFORE the I2C slave comes up, and only when
 * RG_CFG_FLAG_BP_ENABLE is set. Factory default = disabled = every pin in
 * the safe state (input + pull-up, PWM 0), which is what a host that is
 * not present must see. */
struct rg_boot_profile {
	uint8_t gpio_dir;
	uint8_t gpio_out;
	uint8_t pwm_duty[4];
} __attribute__((packed));

/* ── Persisted configuration block (1 row at RG_CFG_FLASH_ADDR) ──────── */
#define RG_CFG_MAGIC           0x5247u  /* 'RG' */
#define RG_CFG_LAYOUT          0x01u

struct rg_config {
	uint16_t magic;
	uint8_t  layout;
	uint8_t  addr;         /* I2C address, rg_addr_valid()              */
	uint8_t  flags;        /* RG_CFG_FLAG_*                             */
	uint8_t  reserved;
	struct rg_boot_profile bp;
	uint16_t crc16;        /* over all preceding bytes                  */
} __attribute__((packed));

/* ── Boot metadata (1 row at RG_META_FLASH_ADDR) ─────────────────────── */
#define RG_META_MAGIC          0x5247u
#define RG_META_FLAG_UPGRADE   0x01u   /* bootcount armed: OTA pending     */

struct rg_meta {
	uint16_t magic;
	uint8_t  layout;
	uint8_t  active_slot;
	uint8_t  boot_count;
	uint8_t  bootlimit;
	uint8_t  flags;
	uint8_t  reserved;       /* bootloader self-test trial counter; 0 = none */
	uint32_t slot_len[2];    /* 0 = slot not programmed                  */
	uint32_t slot_crc32[2];  /* computed when the slot was installed     */
	uint16_t crc16;
} __attribute__((packed));

/* ── CRC helpers (shared by both images) ─────────────────────────────── */
/* CRC-16/CCITT-FALSE: poly 0x1021, init 0xFFFF, no reflection. */
static inline uint16_t rg_crc16_update(uint16_t crc, const void *data, size_t len)
{
	const uint8_t *p = (const uint8_t *)data;
	while (len--) {
		crc ^= (uint16_t)(*p++) << 8;
		for (int i = 0; i < 8; i++)
			crc = (crc & 0x8000u) ? (uint16_t)((crc << 1) ^ 0x1021u)
					      : (uint16_t)(crc << 1);
	}
	return crc;
}

static inline uint16_t rg_crc16(const void *data, size_t len)
{
	return rg_crc16_update(0xFFFFu, data, len);
}

/* CRC-32 (poly 0xEDB88320, init 0xFFFFFFFF, final xor) for images. */
static inline uint32_t rg_crc32_update(uint32_t crc, const void *data, size_t len)
{
	const uint8_t *p = (const uint8_t *)data;
	while (len--) {
		crc ^= *p++;
		for (int i = 0; i < 8; i++)
			crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1u)));
	}
	return crc;
}

static inline uint32_t rg_crc32_final(uint32_t crc)
{
	return crc ^ 0xFFFFFFFFu;
}

/* ── Validity helpers ────────────────────────────────────────────────── */
static inline uint16_t rg_config_crc(const struct rg_config *c)
{
	return rg_crc16(c, offsetof(struct rg_config, crc16));
}

static inline int rg_config_valid(const struct rg_config *c)
{
	return c->magic == RG_CFG_MAGIC &&
	       c->layout == RG_CFG_LAYOUT &&
	       rg_addr_valid(c->addr) &&
	       c->crc16 == rg_config_crc(c);
}

static inline void rg_config_default(struct rg_config *c)
{
	memset(c, 0, sizeof(*c));
	c->magic = RG_CFG_MAGIC;
	c->layout = RG_CFG_LAYOUT;
	c->addr = RG_I2C_ADDR_DEFAULT;
	c->flags = 0;
	c->crc16 = rg_config_crc(c);
}

static inline uint16_t rg_meta_crc(const struct rg_meta *m)
{
	return rg_crc16(m, offsetof(struct rg_meta, crc16));
}

static inline int rg_meta_valid(const struct rg_meta *m)
{
	return m->magic == RG_META_MAGIC &&
	       m->layout == RG_CFG_LAYOUT &&
	       m->active_slot <= RG_SLOT_B &&
	       m->crc16 == rg_meta_crc(m);
}

static inline void rg_meta_default(struct rg_meta *m)
{
	memset(m, 0, sizeof(*m));
	m->magic = RG_META_MAGIC;
	m->layout = RG_CFG_LAYOUT;
	m->active_slot = RG_SLOT_A;
	m->bootlimit = 3;
	m->crc16 = rg_meta_crc(m);
}

#endif /* SAMD21_PROTO_H */
