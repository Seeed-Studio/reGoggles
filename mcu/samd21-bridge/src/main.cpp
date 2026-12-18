/*
 * samd21-ioexp — IO-expander application firmware for the reGoggles MODULE2
 * board (U7, ATSAMD21G18A-MU). Runs from slot A or B at 0x4000/0x20000; the
 * bootloader at 0x0000 validates and jumps here.
 *
 * Wire = SERCOM3 on PA22/PA23 — the pins wired through R45/R41 + NMOS level
 * shifters to the shared camera I2C bus (V881 TWI1).
 *
 * Layout of this file is deliberately thin: transport (i2c_slave), register
 * map (regs), persistence (config + nvstore) and pin hardware (hal) each
 * live in their own module. Protocol facts live in include/samd21_proto.h.
 */
#include <Arduino.h>

#include "config.h"
#include "hal.h"
#include "i2c_fwd.h"
#include "i2c_slave.h"
#include "regs.h"

/* The app may be linked into slot A (0x4000) or slot B (0x20000), and may
 * also be flashed standalone over SWD. Derive VTOR from the address we are
 * actually executing at instead of hard-coding a base: the bootloader has
 * already set it, but a standalone image must not clobber it with a guess. */
static uint32_t running_slot_base(void)
{
	uint32_t pc;

	__asm volatile ("mov %0, pc" : "=r"(pc));
	if (pc >= RG_SLOT_B_BASE && pc < RG_SLOT_B_BASE + RG_SLOT_SIZE)
		return RG_SLOT_B_BASE;
	if (pc >= RG_SLOT_A_BASE && pc < RG_SLOT_A_BASE + RG_SLOT_SIZE)
		return RG_SLOT_A_BASE;
	return 0;   /* not running from a slot: leave VTOR alone */
}

void setup(void)
{
	/* A bootloader hands over with interrupts masked; the serial
	 * peripheral and millis() both need them. */
	__enable_irq();

	/* 1. Safe state first: every expanded pin an input with pull-up and
	 *    PWM at zero. A module whose host is absent must not drive
	 *    anything (SPEC §4.2). */
	hal::gpio_safe();
	hal::pwm_init();
	hal::adc_init();        /* SERCOM2 master for the J9 forward bus */
	hal::intfwd_init();     /* PA15 input, 8 EIC pins plain inputs: PH6 high */

	/* 2. Identity + boot profile from flash. */
	cfg_begin();
	regs_begin();
	uint32_t confirm_base = running_slot_base();
	if (confirm_base)
		regs_confirm_boot(confirm_base == RG_SLOT_B_BASE ? RG_SLOT_B
								: RG_SLOT_A);

	/* 3. Optional persisted boot profile, applied BEFORE the slave
	 *    answers so the module is in its role even with no host. */
	if (cfg_boot_profile_enabled()) {
		const struct rg_boot_profile *bp = cfg_boot_profile();

		hal::gpio_apply_dir(bp->gpio_dir);
		hal::gpio_apply_out(bp->gpio_out);
		for (unsigned i = 0; i < 4; i++)
			hal::pwm_set(i, bp->pwm_duty[i]);
	}

	/* 4. Transport last: the address is either the factory default or the
	 *    persisted one, and only now does the bus start answering. */
	uint32_t base = running_slot_base();
	if (base)
		SCB->VTOR = base;
	i2c_begin(cfg_addr());

	/* Forward master LAST: SERCOM3 (Wire slave) GCLK write is the one
	 * that reliably lands; SERCOM0's init after it avoids the GCLK
	 * back-to-back race (bench 2026-11-09: SERCOM0/2 before SERCOM3
	 * = dead peripheral, after = TBD). */
	fwd::begin();
}

void loop(void)
{
	i2c_poll();        /* stuck-bus self-heal                        */
	fwd::drill_service(); /* host-commanded line drill (~10 s)       */
	fwd::service();    /* run an armed downstream transfer            */
	hal::adc_poll();   /* one background conversion per pass         */
	hal::intfwd_service(); /* keep PA15 level in sync with sources    */
	cfg_service();     /* deferred flash work + scheduled reset      */
}