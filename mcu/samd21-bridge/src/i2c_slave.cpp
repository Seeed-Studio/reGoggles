#include "i2c_slave.h"

#include <Wire.h>

#include "config.h"
#include "regs.h"

static volatile uint8_t reg_ptr;
static volatile bool have_addr;
static uint8_t active_addr;

/* SMEN (smart mode) enables hardware auto-ACK of received data bytes, which
 * removes most clock-stretch windows. CTRLB is write-synchronised: a plain
 * read-modify-write while ENABLE=1 can be silently dropped. */
static void slave_set_smen(void)
{
	SERCOM3->I2CS.CTRLA.bit.ENABLE = 0;
	while (SERCOM3->I2CS.SYNCBUSY.reg) ;
	SERCOM3->I2CS.CTRLB.bit.SMEN = 1;
	while (SERCOM3->I2CS.SYNCBUSY.reg) ;
	SERCOM3->I2CS.CTRLA.bit.ENABLE = 1;
	while (SERCOM3->I2CS.SYNCBUSY.reg) ;
}

/* The Arduino core only enables the SERCOM CORE clock; address detection
 * also needs the SLOW clock. Without it AMATCH never fires (bench-verified
 * 2026-10-21). */
static void slave_slow_clock(void)
{
	while (GCLK->STATUS.bit.SYNCBUSY) ;
	GCLK->CLKCTRL.reg = GCLK_CLKCTRL_ID(GCLK_CLKCTRL_ID_SERCOMX_SLOW_Val) |
			    GCLK_CLKCTRL_GEN_GCLK0 | GCLK_CLKCTRL_CLKEN;
	while (GCLK->STATUS.bit.SYNCBUSY) ;
}

/* First byte after the address is the register pointer, the rest are data
 * (auto-increment). */
static void consume_write_bytes(void)
{
	while (Wire.available()) {
		uint8_t d = (uint8_t)Wire.read();
		if (!have_addr) {
			reg_ptr = d;
			have_addr = true;
		} else if (reg_ptr == RG_REG_FWD_WBUF) {
			/* WBUF is a parked FIFO sink: every byte in the burst
			 * goes into the stage buffer and the pointer stays —
			 * the host follows with a separate GO write
			 * (samd21_fwd_xfer sends the GO as its own 2-byte
			 * write). Matches SPEC §3.1 "写时清空缓冲" semantics. */
			regs_write(reg_ptr, d);
		} else {
			regs_write(reg_ptr, d);
			reg_ptr++;
		}
	}
}

static void on_receive(int n)
{
	(void)n;
	cfg_mark_seen();
	consume_write_bytes();
	have_addr = false;
}

/* Combined transaction: the core defers onReceive to STOP, so pointer and
 * data bytes are still queued when onRequest runs. Drain them first or the
 * read would serve the previous register (SPEC §2.1). */
/* Bytes offered per read transaction. The master clocks out as many as it
 * needs and simply stops; offering a burst is what makes a multi-byte read
 * work, otherwise the tail comes back as 0xFF padding. Must cover the
 * largest forwarded result read: 2 (STAT/RESLEN) + 31 (fwd max) = 33.
 * The SAMD21 Wire TX/RX ring buffers are 256 bytes (Wire.h), so 40 is
 * safe; the slave clears the TX ring on every request. */
#define RG_READ_BURST 40

static void on_request(void)
{
	cfg_mark_seen();
	consume_write_bytes();

	for (int i = 0; i < RG_READ_BURST; i++) {
		Wire.write(regs_read((uint8_t)reg_ptr));
		if (reg_ptr != RG_REG_FWD_RBUF)   /* FIFO register: park here so a
			* burst read drains consecutive result bytes */
			reg_ptr++;
	}
}

void i2c_begin(uint8_t addr)
{
	active_addr = addr;
	Wire.begin(addr);
	slave_slow_clock();
	Wire.onReceive(on_receive);
	Wire.onRequest(on_request);
	slave_set_smen();
	/* The Arduino SERCOM driver installs the slave at the lowest NVIC
	 * priority (3). A forwarded-edge storm at a higher priority would
	 * starve it and hold SCL stretched, so the slave must outrank every
	 * application interrupt; the EIC is kept one step below. */
	NVIC_SetPriority(SERCOM3_IRQn, 0);
	reg_ptr = 0;
	have_addr = false;
}

void i2c_reinit(void)
{
	Wire.end();
	SERCOM3->I2CS.CTRLA.bit.ENABLE = 0;
	while (SERCOM3->I2CS.SYNCBUSY.reg) ;
	SERCOM3->I2CS.STATUS.reg = SERCOM_I2CS_STATUS_BUSERR | SERCOM_I2CS_STATUS_LOWTOUT;

	Wire.begin(active_addr);
	slave_slow_clock();
	Wire.onReceive(on_receive);
	Wire.onRequest(on_request);
	slave_set_smen();
	NVIC_SetPriority(SERCOM3_IRQn, 0);

	reg_ptr = 0;
	have_addr = false;
}

void i2c_poll(void)
{
	/* LOWTOUT = the hardware itself saw SCL held low. Re-initialising
	 * releases the line within one loop pass instead of leaving the bus
	 * unusable until the next reset. */
	if (SERCOM3->I2CS.STATUS.bit.LOWTOUT || SERCOM3->I2CS.STATUS.bit.BUSERR) {
		i2c_reinit();
		return;
	}

	/* Quick-write probe (address + STOP, no data): the Wire AMATCH handler
	 * can leave SCL stretched until the host TWI times out (~3s stall,
	 * bench 2026-11-17). The ISR clears AMATCH in microseconds — if it is
	 * still latched after 1ms the ISR is not progressing, so finish the
	 * transaction ourselves; re-init if that doesn't clear it either. */
	static uint32_t stuck_since;
	uint32_t now = millis();
	if (SERCOM3->I2CS.INTFLAG.bit.AMATCH || SERCOM3->I2CS.INTFLAG.bit.DRDY) {
		if (!stuck_since) {
			stuck_since = now ? now : 1;
		} else if (now - stuck_since >= 3) {
			i2c_reinit();
			stuck_since = 0;
		} else if (now - stuck_since >= 1) {
			/* CTRLB is write-synchronised: an unguarded write is
			 * silently dropped while ENABLE=1 — wait around it. */
			while (SERCOM3->I2CS.SYNCBUSY.reg) ;
			SERCOM3->I2CS.CTRLB.reg =
				(SERCOM3->I2CS.CTRLB.reg &
				 ~SERCOM_I2CS_CTRLB_ACKACT) |
				SERCOM_I2CS_CTRLB_CMD(3);
			while (SERCOM3->I2CS.SYNCBUSY.reg) ;
		}
	} else {
		stuck_since = 0;
	}
}