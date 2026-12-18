#include "regs.h"

#include <samd21_proto.h>

#include "config.h"
#include "hal.h"
#include "i2c_fwd.h"
#include "nvstore.h"

static rg_meta s_meta;
static bool s_meta_ok;

void regs_begin(void)
{
	s_meta_ok = nv::read_meta(&s_meta);
	if (!s_meta_ok)
		rg_meta_default(&s_meta);
}

/* Confirm that the slot we are running from actually came up. The bootloader
 * armed a bootcount before jumping here; clearing it now is what stops the
 * rollback from firing on the NEXT boot (SPEC §6.2). Called from setup()
 * after the hardware is initialised, so a crash before this point still
 * counts as a failed boot. */
void regs_confirm_boot(uint8_t running_slot)
{
	if (!(s_meta.flags & RG_META_FLAG_UPGRADE))
		return;

	/* Only the slot the metadata points at may confirm: after a fallback
	 * the bootloader has already re-pointed active_slot. */
	if (running_slot != s_meta.active_slot)
		return;

	s_meta.flags &= (uint8_t)~RG_META_FLAG_UPGRADE;
	s_meta.boot_count = 0;
	nv::write_meta(&s_meta);
}

static uint8_t fw_state(void)
{
	uint8_t v = 0;

	if (s_meta.slot_len[RG_SLOT_A] && s_meta.slot_crc32[RG_SLOT_A])
		v |= RG_FW_STATE_SLOT_A_OK;
	if (s_meta.slot_len[RG_SLOT_B] && s_meta.slot_crc32[RG_SLOT_B])
		v |= RG_FW_STATE_SLOT_B_OK;
	if (s_meta.active_slot == RG_SLOT_B)
		v |= RG_FW_STATE_ACTIVE_B;
	return v;
}

/* SAMD21 128-bit serial number: four 32-bit words at fixed NVM
 * controller addresses, exposed at SERIAL 0x70-0x7F in ascending
 * address order, each word little-endian as stored. Cached into RAM on
 * first access: the slave serves I2C burst bytes in real time, and the
 * NVM-mapped reads carry flash wait states that overrun the byte time -
 * an uncached serving TX-underruns at byte 8 (0xFF tail, measured). */
static uint8_t s_uuid[16];
static bool s_uuid_cached;

static uint8_t serial_uuid_byte(uint8_t idx)
{
	if (!s_uuid_cached) {
		memcpy(s_uuid + 0, (const void *)0x0080A00Cu, 4);
		memcpy(s_uuid + 4, (const void *)0x0080A040u, 4);
		memcpy(s_uuid + 8, (const void *)0x0080A044u, 4);
		memcpy(s_uuid + 12, (const void *)0x0080A048u, 4);
		s_uuid_cached = true;
	}
	return s_uuid[idx];
}

uint8_t regs_read(uint8_t reg)
{
	switch (reg) {
	/* ── system block ── */
	case RG_REG_ID:          return cfg_addr();
	case RG_REG_VERSION:     return RG_APP_PROTO_VERSION;
	case RG_REG_BUILD_ID + 0: return (uint8_t)(RG_BUILD_ID >> 0);
	case RG_REG_BUILD_ID + 1: return (uint8_t)(RG_BUILD_ID >> 8);
	case RG_REG_BUILD_ID + 2: return (uint8_t)(RG_BUILD_ID >> 16);
	case RG_REG_BUILD_ID + 3: return (uint8_t)(RG_BUILD_ID >> 24);
	case RG_REG_FW_STATE:    return fw_state();
	case RG_REG_BOOT_VERSION: return RG_BOOT_PROTO_VERSION;
	case RG_REG_BOOT_COUNT:  return s_meta.boot_count;
	/* Reads back the staged value while a change is pending, so the host
	 * can verify what it staged without a second command. */
	case RG_REG_CONFIG_ADDR: {
		uint8_t st = cfg_staged_addr();
		return st == 0xFF ? cfg_addr() : st;
	}
	case RG_REG_CONFIG_STATE: return cfg_state();
	case RG_REG_CONFIG_FLAGS: return cfg_flags();
	case RG_REG_DBG_EIC_CFG0: return hal::intfwd_eic_cfg_byte(0);
	case RG_REG_DBG_EIC_CFG1: return hal::intfwd_eic_cfg_byte(1);
	case RG_REG_DBG_EIC_CFG2: return hal::intfwd_eic_cfg_byte(2);
	case RG_REG_DBG_EIC_CFG3: return hal::intfwd_eic_cfg_byte(3);
	case RG_REG_DBG_EIC_FLAG: return hal::intfwd_eic_flag();

	/* ── hardware block ── */
	case RG_REG_GPIO_DIR: return hal::gpio_dir();
	case RG_REG_GPIO_OUT: return hal::gpio_out();
	case RG_REG_GPIO_IN:  return hal::gpio_in();

	/* ── interrupt aggregation (8 EIC sources -> PA15) ── */
	case RG_REG_INTFWD_RISE:  return hal::intfwd_rise();
	case RG_REG_INTFWD_FALL:  return hal::intfwd_fall();
	case RG_REG_INTFWD_FIRE:  return 0;      /* write-only command */
	case RG_REG_INTFWD_LEVEL: return hal::intfwd_level();
	case RG_REG_INTFWD_CFG:   return hal::intfwd_cfg();
	case RG_REG_INTFWD_SRC:   return hal::intfwd_src();
	case RG_REG_INTFWD_CNT + 0: return (uint8_t)(hal::intfwd_count() >> 0);
	case RG_REG_INTFWD_CNT + 1: return (uint8_t)(hal::intfwd_count() >> 8);
	case RG_REG_INTFWD_CNT + 2: return (uint8_t)(hal::intfwd_count() >> 16);
	case RG_REG_INTFWD_CNT + 3: return (uint8_t)(hal::intfwd_count() >> 24);
	case RG_REG_INTFWD_PULSE: return hal::intfwd_pulse_get();

	/* ── downstream I2C forward ── */
	case RG_REG_FWD_STAT:   return fwd::status();
	case RG_REG_FWD_LINES: return fwd::lines();
	case RG_REG_FWD_IRQLO: return fwd::irq_lo();
	case RG_REG_FWD_SELFTEST: return fwd::selftest();
	case RG_REG_FWD_RESLEN: return fwd::reslen();
	case RG_REG_FWD_RBUF:   return fwd::rbuf_pop();

	default:
		if (reg >= RG_REG_PWM_BASE && reg < RG_REG_PWM_BASE + 4)
			return hal::pwm_get(reg - RG_REG_PWM_BASE);
		if (reg >= RG_REG_ADC_BASE && reg < RG_REG_ADC_BASE + 8) {
			unsigned ch = (unsigned)((reg - RG_REG_ADC_BASE) >> 1);
			uint16_t v = hal::adc_get(ch);
			/* L and H both serve the latest background conversion. */
			return ((reg - RG_REG_ADC_BASE) & 1) ? (uint8_t)(v >> 8)
							     : (uint8_t)(v & 0xFF);
		}
		/* Identity block: the chip's 128-bit serial number. */
		if (reg >= RG_REG_SERIAL && reg < RG_REG_SERIAL + 16)
			return serial_uuid_byte((uint8_t)(reg - RG_REG_SERIAL));
		/* OTA block, HW_REV (0x80, unimplemented), and every other
		 * undefined address: no data. */
		return 0xFF;
	}
}

void regs_write(uint8_t reg, uint8_t val)
{
	switch (reg) {
	/* ── system block ── */
	case RG_REG_CONFIG_ADDR:
		cfg_stage_addr(val);
		break;

	case RG_REG_CONFIG_CMD:
		switch (val) {
		case RG_CFG_CMD_STAGE:
			break;              /* address staging is implicit */
		case RG_CFG_CMD_COMMIT:
			cfg_commit();
			break;
		case RG_CFG_CMD_ABORT:
			cfg_abort();
			break;
		case RG_CFG_CMD_CLEAR:
			cfg_clear();
			break;
		default:
			break;
		}
		break;

	case RG_REG_BP_ENABLE:
		cfg_stage_bp_enable(val);
		break;
	case RG_REG_BP_DIR:
		cfg_stage_bp_dir(val);
		break;
	case RG_REG_BP_OUT:
		cfg_stage_bp_out(val);
		break;

	/* ── hardware block ── */
	case RG_REG_GPIO_DIR:
		/* While aggregation is enabled the EIC owns all eight pads and
		 * hal::gpio_apply_dir() ignores the write; the host must
		 * disable forwarding before changing directions. */
		hal::gpio_apply_dir(val);
		break;
	case RG_REG_GPIO_OUT:
		hal::gpio_apply_out(val);
		break;

	/* ── interrupt aggregation (8 EIC sources -> PA15) ── */
	case RG_REG_INTFWD_RISE:
		hal::intfwd_set_masks(val, hal::intfwd_fall());
		break;
	case RG_REG_INTFWD_FALL:
		hal::intfwd_set_masks(hal::intfwd_rise(), val);
		break;
	case RG_REG_INTFWD_FIRE:
		hal::intfwd_fire(val);
		break;
	case RG_REG_INTFWD_CFG:
		hal::intfwd_configure(val);
		break;
	case RG_REG_INTFWD_SRC:
		hal::intfwd_clear(val);   /* write 1s to clear those bits */
		break;
	case RG_REG_INTFWD_CNT:
		hal::intfwd_clear_count();
		break;
	case RG_REG_INTFWD_PULSE:
		hal::intfwd_pulse_set(val);
		break;

	/* ── downstream I2C forward ── */
	case RG_REG_FWD_TGT:  fwd::stage_tgt(val); break;
	case RG_REG_FWD_WCNT: fwd::stage_wcnt(val); break;
	case RG_REG_FWD_RCNT: fwd::stage_rcnt(val); break;
	case RG_REG_FWD_WBUF: fwd::wbuf_push(val); break;
	case RG_REG_FWD_LINETEST:
		/* ISR context: just queue it — the ~10 s drill runs in
		 * loop() (fwd::drill_service), keeping the upstream alive. */
		if (val == RG_FWD_LINETEST_KEY)
			fwd::drill_request();
		break;

	case RG_REG_FWD_BUSREC:
		/* ISR context: recover the downstream bus on host demand —
		 * clocks out a stretching/dead slave and un-wedges the
		 * engine's pending byte (i2c_fwd.cpp bus_recovery). */
		if (val == RG_FWD_BUSREC_KEY)
			fwd::bus_recovery();
		break;

	case RG_REG_FWD_GO:
		if (val == RG_FWD_GO_KEY)
			fwd::arm(false, false);
		else if (val == RG_FWD_GO_KEY_PROBE)
			fwd::arm(true, false);
		else if (val == RG_FWD_GO_KEY_COMBINED)
			fwd::arm(false, true);
		else if (val == RG_FWD_GO_KEY_COMBINED_PROBE)
			fwd::arm(true, true);
		break;

	case RG_REG_REBOOT_CMD:
		/* The bootloader entry point: set the flag, let the host finish
		 * its transaction, then reset (handled in cfg_service). */
		if (val == RG_REBOOT_STAY_BOOT)
			cfg_request_stay_boot();
		else if (val == RG_REBOOT_BOOT_APP)
			cfg_request_reboot();
		break;

	default:
		if (reg >= RG_REG_PWM_BASE && reg < RG_REG_PWM_BASE + 4)
			hal::pwm_set((unsigned)(reg - RG_REG_PWM_BASE), val);
		else if (reg >= RG_REG_BP_PWM && reg < RG_REG_BP_PWM + 4)
			cfg_stage_bp_pwm((unsigned)(reg - RG_REG_BP_PWM), val);
		/* Everything else is read-only or undefined: ignore. */
		break;
	}
}