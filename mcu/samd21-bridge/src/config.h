/*
 * config — persisted identity + boot profile, and the rules that keep a bad
 * configuration from bricking the module (SPEC §2.2, §4.2).
 *
 * Two-phase commit: the host stages a value, then commits. Only a commit
 * touches flash, and the flash work happens in loop() -- never inside the
 * Wire interrupt, where a 1 KB row erase would block the bus for ~10 ms.
 */
#ifndef RG_CONFIG_H
#define RG_CONFIG_H

#include <Arduino.h>
#include <samd21_proto.h>

/* Load from flash, validate, fall back to the factory default. */
void cfg_begin(void);

uint8_t cfg_addr(void);        /* effective I2C address                */
uint8_t cfg_state(void);       /* RG_CFG_STATE_*                       */
uint8_t cfg_flags(void);       /* RG_CFG_FLAG_*                        */
uint8_t cfg_staged_addr(void); /* staged value, or 0xFF when none      */

/* Two-phase address change. cfg_stage_addr() only records the value;
 * cfg_commit() persists (deferred) and resets into it. */
void cfg_stage_addr(uint8_t addr);
void cfg_abort(void);
void cfg_commit(void);
void cfg_clear(void);

/* Boot profile: applied by setup() before the I2C slave starts. */
const struct rg_boot_profile *cfg_boot_profile(void);
bool cfg_boot_profile_enabled(void);

/* Boot-profile staging (registers 0x18-0x1E). Values take effect on the
 * next COMMIT together with the address. */
void cfg_stage_bp_enable(uint8_t on);
void cfg_stage_bp_dir(uint8_t dir);
void cfg_stage_bp_out(uint8_t out);
void cfg_stage_bp_pwm(unsigned ch, uint8_t duty);

/* Reset requests from the wire layer (RG_REG_REBOOT_CMD). */
void cfg_request_stay_boot(void);   /* flag persisted, then reset        */
void cfg_request_reboot(void);      /* plain reset, no flash write       */

/* Probation: a freshly committed address is unconfirmed until the host
 * talks to us. No traffic for RG_PROBATION_MS reverts to the default, so a
 * wrong address cannot make the module unreachable. */
void cfg_mark_seen(void);
void cfg_service(void);        /* deferred flash work; call every loop */

#endif /* RG_CONFIG_H */