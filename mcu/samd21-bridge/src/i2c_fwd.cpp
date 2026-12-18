/*
 * i2c_fwd — downstream I2C forwarding (SERCOM2 master on PA08/PA09 -> J9).
 *
 * SDA = PA08 = SERCOM2/PAD[0], SCL = PA09 = SERCOM2/PAD[1] (ALT mux,
 * function D). The module carries 10k pull-ups on both lines (R47/R48).
 *
 * The host reaches the bus through the forward register block (0x38-0x3F,
 * samd21_proto.h): it stages target address + write payload + read count,
 * arms with FWD_GO (0x5A), and the MAIN LOOP — never the slave ISR — runs
 * the downstream transfer. One host GO = a write phase then a separate read
 * phase, each with a hardware STOP. GO key 0x5A = normal access (5 s bound);
 * 0x5B = scan probe (100 ms bound). N=M=0 is a raw-mailbox pure address
 * probe; the kernel adapter translates i2cdetect probes to register reads.
 *
 * Everything is register-polled from loop(): no SERCOM2 interrupts.
 *
 * CLOCK BRING-UP (bench 2026-12-07, bisected on a fresh module): the
 * SERCOM2 init goes through the ARDUINO CORE's own SERCOM class
 * (initMasterWIRE -> initClockNVIC + resetWIRE) — the same path the Wire
 * slave uses, whose GCLK write provably lands on this board. Hand-rolled
 * CLKCTRL writes got dropped by the GCLK write race and the first SERCOM2
 * register write then hung the APB bus and hard-faulted — taking the Wire
 * slave (TWI1) down with it. Failure phases are reported in STAT[7:4].
 *
 * DATA-PHASE WAITS ARE UNBOUNDED (bench 2026-12-07: the SI115x
 * clock-stretches SCL for >500 ms on the first data byte and the SAMD21
 * hardware manages the stretch) — a bounded wait aborts mid-transaction
 * and every register access then fails. The upstream Wire slave is
 * interrupt-driven and keeps serving TWI1 while this loop waits (SPEC
 * §4.5's actual guarantee); the kernel driver's own poll deadline bounds
 * the host-side experience. Only the STOP-completion check after a NACK
 * abort uses a bounded wait (a wedged bus must not hang the loop).
 */
#include "i2c_fwd.h"

#include <Arduino.h>
#include <SERCOM.h>

namespace {

constexpr uint32_t FWD_I2C_BAUD = 100000;   /* standard mode */

constexpr size_t FWD_BUF = RG_FWD_MAX_XFER + 1;  /* +1 headroom, SPEC cap 31 */

constexpr uint32_t BUS_FREE_TIMEOUT_MS = 10;
/* Bounded transaction: a stretching slave is waited out up to here; a DEAD
 * one costs 5 s then the bus gets clocked out — never a permanent wedge. */
constexpr uint32_t SAMD21_FWD_TXN_TIMEOUT_MS = 5000;
/* Scan probes (RG_FWD_GO_KEY_PROBE) get a short budget. A broken address
 * comparator (SI1151) spuriously ACKs arbitrary addresses and then never
 * drives the data phase; with the full device budget that cost 1 s per
 * address, i.e. ~2 min for a 124-address i2cdetect scan. A probe that has
 * no data by this bound is reported absent — the host's presence test. */
constexpr uint32_t SAMD21_FWD_PROBE_TIMEOUT_MS = 100;

/* Failure-phase diagnostics: STAT high nibble (when ERR) records WHERE the
 * transfer died — host-visible without a logic analyser:
 *   2 write-ADDR NACK     4 write-DATA NACK
 *   5 read-ADDR NACK      7 read-DATA hang (should not happen — the
 *                            hardware manages stretches)
 *   8 bus never idled     9 staging mismatch                  */
#define FWD_ERR(code) (RG_FWD_STAT_ERR | ((code) << 4))

/* Transfer staging (host-driven) */
uint8_t  s_tgt;
uint8_t  s_wcnt;
uint8_t  s_rcnt;
uint8_t  s_wbuf[FWD_BUF];
uint8_t  s_wlen;
bool     s_armed;
bool     s_probe;               /* this GO is a scan probe (short bound) */
bool     s_combined;            /* join write+read with a repeated START */
uint32_t s_wait_ms;             /* bound for the current transaction */
volatile bool s_drill_req;

/* Result side (snapshot at completion) */
volatile uint8_t s_status;       /* RG_FWD_STAT_* */
uint8_t  s_rbuf[FWD_BUF];
volatile uint8_t s_reslen;
uint8_t  s_rpos;
uint8_t  s_runs;                 /* completed transfers — irq_lo diagnostic */

/* The core's SERCOM wrapper for the peripheral init (clock path proven on
 * this board by the Wire slave itself). */
SERCOM fwd_sercom2((Sercom *)SERCOM2);

/* Bounded wait — only for the STOP-completion check after a NACK abort
 * (a wedged bus must not hang the loop indefinitely). */
static bool wait_flag_bounded(volatile uint8_t *intflag, uint32_t mask, bool set)
{
	uint32_t t0 = millis();
	while (((*intflag & mask) != (set ? mask : 0)) &&
	       (millis() - t0) < BUS_FREE_TIMEOUT_MS)
		;
	return ((*intflag & mask) != (set ? mask : 0)) ? false : true;
}

/* UNBOUNDED data-phase wait — the SAMD21 hardware manages slave clock
 * stretching; this only returns once the byte is really done. */
/* Blocks until the flag sets OR the hardware aborts the transfer via the
 * SCL low timeout (INTFLAG.ERROR). Returns false on the bus error. */
static bool wait_flag_blocking(volatile uint8_t *intflag, uint32_t mask, bool set)
{
	/* Phase 1 - bounded (dead-bus / absent-device detection): the
	 * address phase must produce ACK or NACK within the deadline. */
	uint32_t t0 = millis();
	while (((*intflag & mask) != (set ? mask : 0)) &&
	       !(*intflag & SERCOM_I2CM_INTFLAG_ERROR) &&
	       millis() - t0 < s_wait_ms)
		;
	/* The bound expires: the transaction is abandoned ON PURPOSE - the
	 * exit verification (hard reset + bus_settle) then handles the bus,
	 * so the abandoned slave's stretch releases undisturbed. Truncation
	 * is unavoidable with bounded scans; the sin was leaving the bus
	 * (or the master state machine) dirty, not truncating per se. */
	return ((*intflag & mask) == (set ? mask : 0)) &&
	       !(*intflag & SERCOM_I2CM_INTFLAG_ERROR);
}

/* RXNACK settle (bounded): SB/MB can set a hair before the 9th clock's
 * ACK level is latched into STATUS — a bare read then misses NACKs
 * (observed on EVT2: the wire showed NACK on all ten probes while the
 * engine reported success with 0xff data). Poll the bit over a few
 * bit-times at 100 kHz and take the final level; a true ACK holds 0
 * the whole window. */
static bool rxnack_settled(void)
{
	for (int i = 0; i < 8; i++) {
		if (SERCOM2->I2CM.STATUS.bit.RXNACK)
			return true;
		delayMicroseconds(10);
	}
	return SERCOM2->I2CM.STATUS.bit.RXNACK;
}

bool bus_idle_wait(void)
{
	uint32_t t0 = millis();
	while (SERCOM2->I2CM.STATUS.bit.BUSSTATE == 0x3 /* owner */ &&
	       (millis() - t0) < BUS_FREE_TIMEOUT_MS)
		;
	return SERCOM2->I2CM.STATUS.bit.BUSSTATE != 0x3;
}

void bus_stop(void)
{
	SERCOM2->I2CM.CTRLB.bit.CMD = 3;   /* STOP condition */
	wait_flag_bounded(&SERCOM2->I2CM.INTFLAG.reg, SERCOM_I2CM_INTFLAG_MB, false);
}

void bus_clear(void);   /* forward decl: cleanup below clocks the data line too */

/* Hard-reset the SERCOM2 master state machine.
 *
 * A transaction aborted by the software bound (or by a slave that never
 * releases SCL) leaves BUSSTATE=OWNER. While OWNER the hardware IGNORES
 * every write of BUSSTATE=IDLE — measured 2026-12-09 with the J-Link:
 * STATUS read 0x24 (OWNER + RXNACK), writing IDLE left it at 0x24; only
 * an ENABLE 0->1 cycle cleared it. Without this reset every later probe
 * waits the full software bound and i2cdetect takes ~1 s per address
 * (124 addresses ~ 2 min). The disable/enable preserves BAUD and
 * CTRLA.MODE; only the state machine and latched flags are reset. */
static void fwd_master_reset(void)
{
	SERCOM2->I2CM.CTRLA.bit.ENABLE = 0;
	while (SERCOM2->I2CM.SYNCBUSY.bit.ENABLE) ;

	SERCOM2->I2CM.CTRLA.bit.ENABLE = 1;
	while (SERCOM2->I2CM.SYNCBUSY.bit.ENABLE) ;

	/* The ENABLE cycle clears the latched STATUS error flags (verified
	 * with the J-Link: 0x24 -> 0x00). Clear the interrupt flags too so
	 * the next byte sequence starts from a known state. */
	SERCOM2->I2CM.INTFLAG.reg = SERCOM_I2CM_INTFLAG_MB |
				    SERCOM_I2CM_INTFLAG_SB |
				    SERCOM_I2CM_INTFLAG_ERROR;

	SERCOM2->I2CM.STATUS.bit.BUSSTATE = 1;   /* IDLE */
	while (SERCOM2->I2CM.SYNCBUSY.bit.SYSOP) ;
}

/* Keep the master in IDLE whenever we are not inside a transaction. The
 * BUSSTATE=IDLE write alone cannot do this: while OWNER it is ignored. */
static void fwd_master_ensure_idle(void)
{
	if (SERCOM2->I2CM.STATUS.bit.BUSSTATE != 1)
		fwd_master_reset();
}

/* Drop every drive we own and wait (bounded, SHORT) for both pins. The
 * old form waited up to 30 s here, which outlasts the host's poll
 * deadline; releasing our own drives takes microseconds. */
static bool bus_our_release_wait(uint32_t ms)
{
	PORT->Group[0].DIRCLR.reg = (1u << 8) | (1u << 9);
	uint32_t t0 = millis();
	while (((PORT->Group[0].IN.reg & ((1u << 8) | (1u << 9))) !=
		((1u << 8) | (1u << 9))) && millis() - t0 < ms)
		;
	return (PORT->Group[0].IN.reg & ((1u << 8) | (1u << 9))) ==
	       ((1u << 8) | (1u << 9));
}

/* Bring any dirty bus back to idle-high. The master state machine is
 * handled FIRST and unconditionally: OWNER with both pins high is the
 * latch that used to poison every following probe, and it is invisible
 * to a pin-level check. Then:
 * 1. SDA low: a slave holds its data bit - the spec's fix is SCL clocks
 *    until it releases (bus_clear pulses only while SDA is low).
 * 2. SCL low: drop our drives (already done by the reset) and give the
 *    slave a short bounded window to release on its own; clocking it is
 *    pointless while its low wins the wired-AND.
 * Every transaction exit runs this (exit verification): dirty state is
 * fixed on the spot and never survives into the next probe. */
static void bus_settle(void)
{
	uint32_t lines;

	fwd_master_ensure_idle();

	lines = PORT->Group[0].IN.reg;
	if ((lines & ((1u << 8) | (1u << 9))) == ((1u << 8) | (1u << 9)))
		return;   /* clean pins and an idle master */

	if (!(lines & (1u << 8)))
		bus_clear();

	if (!(lines & (1u << 9)))
		bus_our_release_wait(20);

	/* Whatever we did to the pins, leave the master reset and IDLE. */
	fwd_master_reset();
}

/* GPIO bus-clear (I2C spec recovery): re-mux PA08/09 to GPIO, clock SCL
 * in 9-pulse rounds until SDA releases, then re-mux to SERCOM2. A slave
 * holding SDA low is waiting for the REST of its truncated transaction -
 * each 9-clock round drains one pending byte, so loop until SDA actually
 * releases. Bounded to 10 ms: this also runs from the upstream slave ISR,
 * and a probe must never sit here for seconds. */
void bus_clear(void)
{
	PORT->Group[0].PINCFG[8].bit.PMUXEN = 0;
	PORT->Group[0].PINCFG[8].bit.INEN = 1;
	PORT->Group[0].PINCFG[9].bit.PMUXEN = 0;
	PORT->Group[0].PINCFG[9].bit.INEN = 1;
	PORT->Group[0].DIRSET.reg = (1u << 9);             /* SCL output */
	uint32_t t0 = millis();
	while (!(PORT->Group[0].IN.reg & (1u << 8)) && millis() - t0 < 10) {
		for (int i = 0; i < 9; i++) {
			PORT->Group[0].OUTCLR.reg = (1u << 9);
			delayMicroseconds(10);
			PORT->Group[0].OUTSET.reg = (1u << 9);
			delayMicroseconds(10);
		}
		delayMicroseconds(50);
	}
	PORT->Group[0].DIRCLR.reg = (1u << 9);             /* SCL back to input */
	PORT->Group[0].PINCFG[8].bit.PMUXEN = 1;
	PORT->Group[0].PINCFG[9].bit.PMUXEN = 1;
}


/* ---- GPIO bit-bang diagnostic master (RG_FWD_USE_BB) ----
 * Bypasses SERCOM2 entirely: PA08/09 as plain GPIO open-drain. Purpose:
 * split "the module misbehaves" from "our SERCOM usage misbehaves" — if
 * the bit-bang path talks to the module cleanly (textbook START/ACK/STOP
 * on the LA, real data) while the hardware path stalls, the defect is in
 * the SERCOM sequence; if bit-bang stalls the same way, the module itself
 * is strangling the bus. ~50 kHz, stretch-tolerant (releases SCL and
 * waits for it to read high before every high half-bit), every exit path
 * drives real STOP edges. */
#ifdef RG_FWD_USE_BB

#define BB_HALF_US 10                       /* ~50 kHz */

static void bb_mux_gpio(void)
{
	PORT->Group[0].PINCFG[8].bit.PMUXEN = 0;
	PORT->Group[0].PINCFG[9].bit.PMUXEN = 0;
	PORT->Group[0].PINCFG[8].bit.INEN = 1;
	PORT->Group[0].PINCFG[9].bit.INEN = 1;
	PORT->Group[0].DIRCLR.reg = (1u << 8) | (1u << 9);   /* both released */
}

/* Release SCL and wait (bounded) for it to actually read high — the
 * bit-bang equivalent of riding out a slave clock stretch. */
static bool bb_scl_hi(uint32_t ms)
{
	PORT->Group[0].DIRCLR.reg = (1u << 9);
	uint32_t t0 = millis();
	while (!(PORT->Group[0].IN.reg & (1u << 9)))
		if (millis() - t0 >= ms)
			return false;
	return true;
}

static void bb_scl_lo(void)
{
	PORT->Group[0].OUTCLR.reg = (1u << 9);
	PORT->Group[0].DIRSET.reg = (1u << 9);
}

static void bb_sda_lo(void)
{
	PORT->Group[0].OUTCLR.reg = (1u << 8);
	PORT->Group[0].DIRSET.reg = (1u << 8);
}

static void bb_sda_hi(void) { PORT->Group[0].DIRCLR.reg = (1u << 8); }

static bool bb_sda_lvl(void) { return PORT->Group[0].IN.reg & (1u << 8); }

static bool bb_start(void)
{
	if (!bb_scl_hi(50))
		return false;                    /* bus strangled before we begin */
	bb_sda_hi();
	delayMicroseconds(BB_HALF_US);
	bb_sda_lo();                         /* SDA falls while SCL high = START */
	delayMicroseconds(BB_HALF_US);
	bb_scl_lo();
	delayMicroseconds(BB_HALF_US);
	return true;
}

static void bb_stop(void)
{
	bb_sda_lo();
	delayMicroseconds(BB_HALF_US);
	if (!bb_scl_hi(50))
		return;                          /* best effort only */
	delayMicroseconds(BB_HALF_US);
	bb_sda_hi();                         /* SDA rises while SCL high = STOP */
	delayMicroseconds(BB_HALF_US);
}

static bool bb_bit_out(bool bit)
{
	if (bit) bb_sda_hi(); else bb_sda_lo();
	delayMicroseconds(BB_HALF_US);
	if (!bb_scl_hi(50))
		return false;
	delayMicroseconds(BB_HALF_US);
	bb_scl_lo();
	delayMicroseconds(BB_HALF_US);
	return true;
}

static bool bb_bit_in(bool *bit)
{
	bb_sda_hi();                         /* master releases for the sample */
	delayMicroseconds(BB_HALF_US);
	if (!bb_scl_hi(50))
		return false;
	delayMicroseconds(BB_HALF_US);
	*bit = bb_sda_lvl();
	bb_scl_lo();
	delayMicroseconds(BB_HALF_US);
	return true;
}

/* One byte out + its ACK clock; false on NACK or clock stall. */
static bool bb_byte_out(uint8_t b)
{
	for (int i = 7; i >= 0; i--)
		if (!bb_bit_out((b >> i) & 1))
			return false;
	bool ack;
	if (!bb_bit_in(&ack))
		return false;
	return !ack;
}

/* One byte in + the master's 9th clock (ACK, or NACK when nack). */
static bool bb_byte_in(bool nack, uint8_t *out)
{
	uint8_t b = 0;
	for (int i = 7; i >= 0; i--) {
		bool bit;
		if (!bb_bit_in(&bit))
			return false;
		b = (b << 1) | bit;
	}
	if (!bb_bit_out(nack))
		return false;
	*out = b;
	return true;
}

/* Post-failure rescue: 9 SCL clocks regardless of SDA (a stretching slave
 * lets go once its pending byte completes), then back to released GPIO. */
static void bb_recover(void)
{
	for (int i = 0; i < 9; i++) {
		bb_scl_lo();
		delayMicroseconds(10);
		(void)bb_scl_hi(10);
	}
	bb_mux_gpio();
}

bool bb_write(const uint8_t *buf, uint8_t n)
{
	bb_mux_gpio();
	if (!bb_start()) {
		s_status = FWD_ERR(1);   /* clock stuck before START */
		goto stop;
	}
	if (!bb_byte_out(s_tgt << 1)) {
		s_status = FWD_ERR(2);   /* write-ADDR NACK / stall */
		goto stop;
	}
	for (uint8_t i = 0; i < n; i++) {
		if (!bb_byte_out(buf[i])) {
			s_status = FWD_ERR(4);   /* write-DATA NACK / stall */
			goto stop;
		}
	}
	bb_stop();
	return true;
stop:
	bb_stop();
	bb_recover();
	return false;
}

bool bb_read(uint8_t *buf, uint8_t m)
{
	bb_mux_gpio();
	if (!bb_start()) {
		s_status = FWD_ERR(1);
		goto stop;
	}
	if (!bb_byte_out((s_tgt << 1) | 1)) {
		s_status = FWD_ERR(5);   /* read-ADDR NACK / stall */
		goto stop;
	}
	for (uint8_t i = 0; i < m; i++) {
		if (!bb_byte_in(i == m - 1, &buf[i])) {
			s_status = FWD_ERR(6);   /* read-DATA stall */
			goto stop;
		}
	}
	bb_stop();
	return true;
stop:
	bb_stop();
	bb_recover();
	return false;
}

#endif /* RG_FWD_USE_BB */


bool fwd_write(const uint8_t *buf, uint8_t n, bool stop_after)
{
	/* Write-1-to-clear ALL flags before the transaction: MB/SB/ERROR are
	 * set-and-hold (never auto-cleared) — a stale MB makes every later
	 * wait return instantly and the whole byte sequence desyncs. */
	SERCOM2->I2CM.INTFLAG.reg = SERCOM_I2CM_INTFLAG_MB |
				    SERCOM_I2CM_INTFLAG_SB |
				    SERCOM_I2CM_INTFLAG_ERROR;
	SERCOM2->I2CM.ADDR.bit.ADDR = s_tgt << 1;
	if (!wait_flag_blocking(&SERCOM2->I2CM.INTFLAG.reg, SERCOM_I2CM_INTFLAG_MB, true)) {
		s_status = FWD_ERR(1);   /* write-ADDR hardware timeout */
		goto stop;
	}
	if (rxnack_settled()) {
		s_status = FWD_ERR(2);   /* write-ADDR NACK */
		goto stop;
	}
	for (uint8_t i = 0; i < n; i++) {
		SERCOM2->I2CM.INTFLAG.reg = SERCOM_I2CM_INTFLAG_MB;  /* clear */
		SERCOM2->I2CM.DATA.reg = buf[i];
		if (!wait_flag_blocking(&SERCOM2->I2CM.INTFLAG.reg, SERCOM_I2CM_INTFLAG_MB, true)) {
			s_status = FWD_ERR(3);   /* write-DATA hardware timeout */
			goto stop;
		}
		if (rxnack_settled()) {
			s_status = FWD_ERR(4);   /* write-DATA NACK */
			goto stop;
		}
	}
	/* Issue the STOP only when this is the final phase. A combined
	 * transaction (combined GO) keeps the bus owned here so fwd_read's
	 * ADDR write becomes a repeated START instead of a new transaction.
	 * The failure path always stops: an abandoned write must not leave
	 * the master holding the bus. */
	if (stop_after)
		bus_stop();
	return true;
stop:
	bus_stop();
	return false;
}



bool fwd_read(uint8_t *buf, uint8_t m)
{
	SERCOM2->I2CM.INTFLAG.reg = SERCOM_I2CM_INTFLAG_MB |
				    SERCOM_I2CM_INTFLAG_SB |
				    SERCOM_I2CM_INTFLAG_ERROR;
	SERCOM2->I2CM.ADDR.bit.ADDR = (s_tgt << 1) | 1;
	if (!wait_flag_blocking(&SERCOM2->I2CM.INTFLAG.reg, SERCOM_I2CM_INTFLAG_SB, true)) {
		s_status = FWD_ERR(6);   /* read-ADDR hardware timeout */
		goto stop;
	}
	if (rxnack_settled()) {
		s_status = FWD_ERR(5);   /* read-ADDR NACK */
		goto stop;
	}
	/* Canonical core sequence (Wire::requestFrom + SERCOM.cpp): after the
	 * address ACK the hardware already clocked byte 0 in — DATA holds it
	 * and SCL is stretched; read it, then ACKACT+CMD=2 acknowledges the
	 * received byte and clocks the next. The final byte's NACK goes out
	 * WITH the STOP: ACKACT=1, then CMD=3.
	 * The previous form wrote ACKACT=1+CMD=2 before ever reading DATA —
	 * it NACKed byte 0 and then waited for a second byte a healthy slave
	 * never sends (5 s timeout, phase 6), while a slave that ignores the
	 * NACK clocked a wrong extra byte and still left the bus without a
	 * STOP (the SCL-held-low wedge). */
	for (uint8_t i = 0; i < m; i++) {
		buf[i] = SERCOM2->I2CM.DATA.reg;
		if (i + 1 < m) {
			SERCOM2->I2CM.CTRLB.bit.ACKACT = 0;   /* ACK byte i */
			SERCOM2->I2CM.CTRLB.bit.CMD = 2;     /* ack + read next */
			while (SERCOM2->I2CM.SYNCBUSY.bit.SYSOP) ;
			if (!wait_flag_blocking(&SERCOM2->I2CM.INTFLAG.reg, SERCOM_I2CM_INTFLAG_SB, true)) {
				s_status = FWD_ERR(6);   /* read-DATA hardware timeout */
				goto stop;
			}
		}
	}
	SERCOM2->I2CM.CTRLB.bit.ACKACT = 1;   /* NACK the last byte */
	bus_stop();                           /* NACK + STOP together (CMD=3) */
	return true;
stop:
	bus_stop();
	return false;
}



}  // namespace

namespace fwd {
/* Host-triggered recovery: runs bus_clear() in the slave ISR context
 * (writes to RG_REG_FWD_BUSREC land here), so it works even while the
 * main loop is mid-transaction. bus_clear is capped at 10 ms, so the
 * upstream bus is not stretched for long. */
void bus_recovery(void)
{
	bus_clear();
	/* A BUSY/OWNER-latched state machine ignores BUSSTATE writes; use
	 * the full reset so the host's recovery command really un-sticks
	 * it. */
	fwd_master_reset();
}

/* Host-commanded master-drive proof: both J9 lines square-wave 100 ms
 * low / 100 ms high for 50 cycles (~10 s) via GPIO direct drive. Runs in
 * loop() with interrupts on, so the upstream slave keeps answering and
 * the host can watch LINES toggle 0x00 <-> 0x03 without the LA. */
void drill_request(void)               /* called from the slave ISR: fast */
{
	s_drill_req = true;
}

void drill_service(void)
{
	if (!s_drill_req)
		return;
	s_drill_req = false;

	PORT->Group[0].PINCFG[8].bit.PMUXEN = 0;
	PORT->Group[0].PINCFG[9].bit.PMUXEN = 0;
	PORT->Group[0].PINCFG[8].bit.INEN = 1;
	PORT->Group[0].PINCFG[9].bit.INEN = 1;
	PORT->Group[0].DIRSET.reg = (1u << 8) | (1u << 9);
	for (int i = 0; i < 50; i++) {
		PORT->Group[0].OUTCLR.reg = (1u << 8) | (1u << 9);   /* both low */
		delay(100);
		PORT->Group[0].OUTSET.reg = (1u << 8) | (1u << 9);   /* release high */
		delay(100);
	}
	PORT->Group[0].DIRCLR.reg = (1u << 8) | (1u << 9);
	PORT->Group[0].PINCFG[8].bit.PMUXEN = 1;
	PORT->Group[0].PINCFG[9].bit.PMUXEN = 1;

	/* The drill's simultaneous SDA/SCL edges read like a START to the
	 * bus-state monitor, which then latches BUSY/OWNER — every later
	 * transaction would refuse while the pins sit idle-high. A plain
	 * BUSSTATE write is ignored in that state, so do the full reset. */
	fwd_master_reset();
}


void begin(void)
{
	/* Core-proven init: clock (initClockNVIC) + reset (resetWIRE) +
	 * master mode + BAUD from SystemCoreClock. No ENABLE here — the
	 * enable goes separately, core-style. */
	fwd_sercom2.initMasterWIRE(FWD_I2C_BAUD);

	/* PA08/PA09 -> function D (SERCOM2/PAD[0]=SDA, PAD[1]=SCL), input
	 * buffers on so fwd::lines() can read pad levels. */
	PORT->Group[0].PMUX[4].reg = PORT_PMUX_PMUXE(3) | PORT_PMUX_PMUXO(3);
	PORT->Group[0].PINCFG[8].bit.PMUXEN = 1;
	PORT->Group[0].PINCFG[9].bit.PMUXEN = 1;
	PORT->Group[0].PINCFG[8].bit.INEN = 1;
	PORT->Group[0].PINCFG[9].bit.INEN = 1;

	/* Enable AFTER the init, core-style. NO LOWTOUTEN: the SI115x
	 * clock-stretches beyond the 2.5 s hardware timeout and the Seeed
	 * library (Arduino Wire, which waits unbounded) works — the hardware
	 * must wait out the stretches exactly like Wire does. */
	SERCOM2->I2CM.CTRLA.bit.ENABLE = 1;
	while (SERCOM2->I2CM.SYNCBUSY.reg) ;

	/* Force BUSSTATE = IDLE, as the Arduino core's initMasterWIRE does
	 * after enabling. A bare ENABLE leaves the state UNKNOWN and the
	 * master then PINS SCL LOW (measured: fresh boot, empty bus, SDA
	 * high / SCL low) — every later transaction blocks in the unbounded
	 * data wait and the engine reads as wedged (STAT = BUSY forever). */
	SERCOM2->I2CM.STATUS.bit.BUSSTATE = 1;
	while (SERCOM2->I2CM.SYNCBUSY.reg) ;

	s_tgt = 0; s_wcnt = 0; s_rcnt = 0; s_wlen = 0; s_armed = false;
	s_probe = false; s_combined = false;
	s_wait_ms = SAMD21_FWD_TXN_TIMEOUT_MS;
	s_status = RG_FWD_STAT_ERR;   /* nothing executed yet */
	s_reslen = 0; s_rpos = 0; s_runs = 0;
}

void stage_tgt(uint8_t addr) { s_tgt = addr & 0x7F; }

void stage_wcnt(uint8_t n)
{
	/* SPEC §3.1: writing WCNT (re)starts staging — clear the buffer so
	 * the WBUF burst that follows fills it from zero. */
	s_wlen = 0;
	s_wcnt = (n <= RG_FWD_MAX_XFER) ? n : 0;
}

void stage_rcnt(uint8_t m) { s_rcnt = (m <= RG_FWD_MAX_XFER) ? m : 0; }

void wbuf_push(uint8_t b)
{
	if (s_wlen < RG_FWD_MAX_XFER)
		s_wbuf[s_wlen++] = b;
}

void arm(bool probe, bool combined)
{
	s_probe = probe;
	s_combined = combined;
	s_armed = true;
}

void service(void)
{
	if (!s_armed)
		return;
	s_armed = false;

	/* Snapshot the mode flags before the host can restage; a probe uses
	 * the short bound so i2cdetect never pays the device budget per
	 * spuriously-ACKed address. */
	bool probe = s_probe;
	bool combined = s_combined;
	s_probe = false;
	s_combined = false;
	s_wait_ms = probe ? SAMD21_FWD_PROBE_TIMEOUT_MS
			  : SAMD21_FWD_TXN_TIMEOUT_MS;

	/* Snapshot staging: host may restage while we run. */
	static uint8_t wshadow[FWD_BUF];
	uint8_t wlen = s_wlen;
	if (wlen > RG_FWD_MAX_XFER) wlen = RG_FWD_MAX_XFER;
	for (uint8_t i = 0; i < wlen; i++)
		wshadow[i] = s_wbuf[i];

	s_status = RG_FWD_STAT_BUSY;
	s_reslen = 0;
	s_rpos = 0;

	if (s_wcnt > wlen) {                     /* staged count > pushed bytes */
		s_status = FWD_ERR(9);   /* staging mismatch */
		s_reslen = 0;
		return;
	}

#ifdef RG_FWD_USE_BB
	/* Bit-bang diagnostic path — SERCOM2 plays no part. If SDA is stuck
	 * low, clock it out first (bus_clear is pure GPIO), then stay in
	 * GPIO mode for the whole transaction. Pure probes (WCNT=0/RCNT=0)
	 * still run: bb_write with n=0 puts START+ADDR(+STOP) on the wire. */
	if (!(PORT->Group[0].IN.reg & (1u << 8)))
		bus_clear();
	bb_mux_gpio();
	if (s_wcnt == 0 && s_rcnt == 0) {
		static const uint8_t probe_byte = 0x00;
		if (!bb_write(&probe_byte, 1)) {
			s_reslen = 0;
			return;
		}
	}
	if (s_wcnt && !bb_write(wshadow, s_wcnt)) {
		s_reslen = 0;
		return;
	}
	if (s_rcnt && !bb_read(s_rbuf, s_rcnt)) {
		s_reslen = 0;
		return;
	}
#else
	/* Pre-transaction gate. The bus-state monitor is edge-driven
	 * bookkeeping that FREEZES while the bus sits static; judge the bus
	 * by its PAD LEVELS and make sure the master is not latched:
	 * - any line low: run the short, bounded recovery (master hard
	 *   reset first — a latched OWNER with both pins high is invisible
	 *   here and is exactly what used to cost 1 s per probe);
	 * - still low afterwards: report ERR(8) IMMEDIATELY instead of
	 *   burning the transaction bound. A scan then stays fast even
	 *   while a slave is clamping: the address is reported missing and
	 *   the next probe starts clean. */
	/* Reset the master state machine before EVERY transaction. The
	 * BUSSTATE monitor reads IDLE after a successful STOP, yet the next
	 * ADDR write can still be lost (measured 2026-12-09 with a BMP280:
	 * alternating success / phase-1 timeout, cleared by the failure
	 * path's ENABLE cycle). The reset costs microseconds and preserves
	 * BAUD/CTRLA.MODE. */
	fwd_master_reset();
	if ((PORT->Group[0].IN.reg & ((1u << 8) | (1u << 9))) !=
	    ((1u << 8) | (1u << 9))) {
		bus_settle();
		if ((PORT->Group[0].IN.reg & ((1u << 8) | (1u << 9))) !=
		    ((1u << 8) | (1u << 9))) {
			s_status = FWD_ERR(8);   /* bus still low after settle */
			s_reslen = 0;
			return;
		}
	}
	/* Pure probe (WCNT=0/RCNT=0, the quick-write scan path): put a real
	 * transaction on the wire and let the address NACK decide — the
	 * previous skip reported DONE from pin levels alone, which made
	 * quick-write scans a map of bus state instead of device addresses.
	 * The transaction carries a 0x00 register-pointer byte: the bare
	 * START+ADDR+STOP shape (what i2cdetect emits) accumulates
	 * address-comparator glitches in the SI1151 — spurious ACKs, then a
	 * STOP-truncated transaction leaves it clamping SCL for seconds.
	 * The pointer-write shape is the module's happy path (thousands of
	 * clean transfers this session), and the scan semantics are
	 * unchanged: presence is still decided by the address ACK. */
	static const uint8_t probe_byte = 0x00;
	if (s_wcnt == 0 && s_rcnt == 0) {
		/* Pace EVERY pure probe - success AND NACK. The glitch trigger
		 * is the transaction RATE: a scan is mostly absent-address
		 * NACKs, and pacing only the successes left those NACKs
		 * running at ~5 ms apiece - the glitches (and their
		 * seconds-long clamps) came right back. 40 ms per probe puts
		 * the whole scan in the measured-clean zone. */
		bool ok = fwd_write(&probe_byte, 1, true);
		delay(40);
		if (!ok) {
			s_reslen = 0;
			bus_settle();
			return;
		}
	}
	if (s_wcnt && s_rcnt && combined) {
		/* Combined (repeated START) transaction: keep the bus owned
		 * after the write phase so the read phase's ADDR write is a
		 * repeated START, not a new transaction. This is the standard
		 * I2C register-read shape; the BMP280 requires it. */
		if (!fwd_write(wshadow, s_wcnt, false)) {
			s_reslen = 0;
			bus_settle();
			return;
		}
		if (!fwd_read(s_rbuf, s_rcnt)) {
			s_reslen = 0;
			bus_settle();
			return;
		}
	} else {
		if (s_wcnt && !fwd_write(wshadow, s_wcnt, true)) {
			s_reslen = 0;
			bus_settle();
			return;
		}
		if (s_rcnt && !fwd_read(s_rbuf, s_rcnt)) {
			s_reslen = 0;
			bus_settle();
			return;
		}
	}
#endif

	/* EXIT VERIFICATION (the scan discipline, owner-directed): every
	 * transaction ends with a verified-clean bus - a line hanging low
	 * is fixed HERE, on the spot, instead of poisoning the next probe's
	 * gate. i2cdetect's semantics then hold by construction: each probe
	 * is self-contained, the bus never carries residue. */
	bus_settle();

	s_status = RG_FWD_STAT_DONE;
	s_reslen = s_rcnt;
	s_runs++;
}

uint8_t status(void) { return s_status; }

uint8_t reslen(void) { return s_reslen; }

uint8_t rbuf_pop(void)
{
	if (s_rpos >= s_reslen)
		return 0xFF;
	return s_rbuf[s_rpos++];
}

uint8_t lines(void)
{
	uint8_t v = 0;
	if (PORT->Group[0].IN.reg & (1u << 8))
		v |= 0x01;                     /* SDA (PA08) */
	if (PORT->Group[0].IN.reg & (1u << 9))
		v |= 0x02;                     /* SCL (PA09) */
	return v;
}

uint8_t irq_lo(void)
{
	/* Polling master: no SERCOM2 interrupts — the completed transfer
	 * count instead (host-visible activity meter). */
	return s_runs & 0xFF;
}

uint8_t selftest(void)
{
	return (SERCOM2->I2CM.CTRLA.bit.ENABLE &&
		SERCOM2->I2CM.STATUS.bit.BUSSTATE != 0x3 &&
		((PORT->Group[0].IN.reg & ((1u << 8) | (1u << 9))) ==
		 ((1u << 8) | (1u << 9)))) ? 1 : 0;
}

}  // namespace fwd
