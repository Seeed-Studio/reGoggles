#include "config.h"
#include "nvstore.h"

/* How long an unconfirmed address may go unheard before we revert. */
#define RG_PROBATION_MS 30000u
/* Delay between persisting and resetting, so the I2C reply completes. */
#define RG_RESET_DELAY_MS 30u

static rg_config s_cfg;
static uint8_t s_cfg_staged = 0xFF;   /* staged address, 0xFF = none */
static rg_boot_profile s_bp;           /* staged boot profile          */
static uint8_t s_bp_enable;            /* staged enable bit            */
static bool s_bp_dirty;
static bool s_pending_write;
static bool s_pending_reset;
static bool s_seen;             /* a transaction arrived this boot     */
static uint32_t s_boot_ms;

void cfg_begin(void)
{
	s_boot_ms = millis();
	s_pending_write = false;
	s_pending_reset = false;
	s_seen = false;
	s_cfg_staged = 0xFF;
	s_bp_dirty = false;

	if (!nv::read_config(&s_cfg)) {
		/* Blank (never programmed) or damaged: factory default. The
		 * distinction only matters for diagnostics. */
		rg_config_default(&s_cfg);
	}

	/* Staged copies start equal to what is in effect. */
	s_bp = s_cfg.bp;
	s_bp_enable = (s_cfg.flags & RG_CFG_FLAG_BP_ENABLE) ? 1 : 0;
}

uint8_t cfg_addr(void) { return s_cfg.addr; }
uint8_t cfg_state(void)
{
	if (s_cfg.flags & RG_CFG_FLAG_PROBATION)
		return RG_CFG_STATE_PROBATION;
	if (s_cfg.addr != RG_I2C_ADDR_DEFAULT || s_cfg.flags ||
	    s_cfg.bp.gpio_dir || s_cfg.bp.gpio_out ||
	    s_cfg.bp.pwm_duty[0] || s_cfg.bp.pwm_duty[1] ||
	    s_cfg.bp.pwm_duty[2] || s_cfg.bp.pwm_duty[3])
		return RG_CFG_STATE_CONFIGURED;
	return RG_CFG_STATE_DEFAULT;
}

uint8_t cfg_flags(void) { return s_cfg.flags; }

uint8_t cfg_staged_addr(void) { return s_cfg_staged; }

void cfg_stage_addr(uint8_t addr)
{
	if (!rg_addr_valid(addr))
		return;
	s_cfg_staged = addr;
}

void cfg_abort(void) { s_cfg_staged = 0xFF; }

void cfg_commit(void)
{
	uint8_t addr = s_cfg_staged;

	if (addr != 0xFF && rg_addr_valid(addr)) {
		if (addr != s_cfg.addr) {
			s_cfg.addr = addr;
			/* Unconfirmed until the host reaches us there. */
			s_cfg.flags |= RG_CFG_FLAG_PROBATION;
		}
		s_cfg_staged = 0xFF;
	}

	/* The boot profile rides the same commit, so address and pin defaults
	 * can never end up half-applied. */
	if (s_bp_dirty) {
		s_cfg.bp = s_bp;
		if (s_bp_enable)
			s_cfg.flags |= RG_CFG_FLAG_BP_ENABLE;
		else
			s_cfg.flags &= (uint8_t)~RG_CFG_FLAG_BP_ENABLE;
		s_bp_dirty = false;
	}

	s_pending_write = true;
	s_pending_reset = true;
}

void cfg_clear(void)
{
	rg_config_default(&s_cfg);
	s_cfg_staged = 0xFF;
	s_pending_write = true;
	s_pending_reset = true;
}

const struct rg_boot_profile *cfg_boot_profile(void) { return &s_cfg.bp; }

bool cfg_boot_profile_enabled(void)
{
	return (s_cfg.flags & RG_CFG_FLAG_BP_ENABLE) != 0;
}

void cfg_stage_bp_enable(uint8_t on)
{
	s_bp_enable = on ? 1 : 0;
	s_bp_dirty = true;
}

void cfg_stage_bp_dir(uint8_t dir)
{
	s_bp.gpio_dir = dir;
	s_bp_dirty = true;
}

void cfg_stage_bp_out(uint8_t out)
{
	s_bp.gpio_out = out;
	s_bp_dirty = true;
}

void cfg_stage_bp_pwm(unsigned ch, uint8_t duty)
{
	if (ch > 3)
		return;
	s_bp.pwm_duty[ch] = duty;
	s_bp_dirty = true;
}

void cfg_request_stay_boot(void)
{
	s_cfg.flags |= RG_CFG_FLAG_STAY_BOOT;
	s_pending_write = true;
	s_pending_reset = true;
}

void cfg_request_reboot(void)
{
	s_pending_reset = true;
}

void cfg_mark_seen(void)
{
	s_seen = true;
	if (s_cfg.flags & RG_CFG_FLAG_PROBATION) {
		s_cfg.flags &= (uint8_t)~RG_CFG_FLAG_PROBATION;
		s_pending_write = true;
	}
}

void cfg_service(void)
{
	/* An unconfirmed address that never gets a transaction is reverted:
	 * the module must stay reachable at the factory address. */
	if (!s_seen && (s_cfg.flags & RG_CFG_FLAG_PROBATION) &&
	    (uint32_t)(millis() - s_boot_ms) > RG_PROBATION_MS) {
		rg_config_default(&s_cfg);
		s_pending_write = true;
		s_pending_reset = true;
	}

	if (s_pending_write) {
		s_pending_write = false;
		if (!nv::write_config(&s_cfg)) {
			/* Flash refused: keep running with the in-RAM state so
			 * the device stays usable; the host sees the mismatch
			 * on the next cfg_state read. */
		}
	}

	if (s_pending_reset) {
		s_pending_reset = false;
		delay(RG_RESET_DELAY_MS);
		NVIC_SystemReset();
	}
}