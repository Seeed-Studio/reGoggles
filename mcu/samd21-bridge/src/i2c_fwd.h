/*
 * i2c_fwd — downstream I2C forwarding (SERCOM2 master on PA08/PA09 -> downstream bus).
 *
 * The MODULE2 ecosystem connector carries a second I2C bus driven by
 * the SAMD21 (SDA=PA08 (silkscreen D8), SCL=PA09 (D9), SERCOM2 ALT).
 * The host reaches it through the forward register block (0x38-0x3F,
 * samd21_proto.h): it stages target address + write payload + read count,
 * arms with FWD_GO, and the MAIN LOOP — never the slave ISR — runs the
 * downstream transfer so the upstream bus is never clock-stretched by it.
 *
 * One host GO = a write phase (pointer + payload) followed by a separate
 * read phase, each with a hardware STOP (the SI115x family rejects a
 * repeated-START combined shape). GO key 0x5A uses the normal device bound;
 * 0x5B is a scan probe with a short bound.
 */
#ifndef I2C_FWD_H
#define I2C_FWD_H

#include <stdint.h>

#include <samd21_proto.h>

namespace fwd {

/* SERCOM2 master bring-up: pins to PIO_SERCOM_ALT + 100 kHz. The clock
 * init goes through the core's SERCOM class (see i2c_fwd.cpp — hand-rolled
 * CLKCTRL writes get dropped by the GCLK write race). */
void begin(void);

/* Staging, driven by regs_write(). */
void stage_tgt(uint8_t addr);
void stage_wcnt(uint8_t n);
void stage_rcnt(uint8_t m);
void bus_recovery(void);   /* host-triggered GPIO bus-clear (ISR-safe) */
void drill_request(void);  /* RG_REG_FWD_LINETEST: queue the line drill    */
void drill_service(void);  /* runs the queued drill from loop() (~10 s)  */
void wbuf_push(uint8_t b);
void arm(bool probe, bool combined);  /* FWD_GO = RG_FWD_GO_KEY* */

/* Runs the armed transfer if any. Called from loop(). */
void service(void);

/* Result side, driven by regs_read(). */
uint8_t status(void);
uint8_t reslen(void);
uint8_t rbuf_pop(void);         /* 0xFF when drained */
uint8_t lines(void);           /* SDA/SCL pad levels — wiring diagnostics */
uint8_t irq_lo(void);
uint8_t selftest(void);           /* one-shot SERCOM0 alive check */           /* low byte of the SERCOM2 IRQ counter */

}  // namespace fwd
#endif  /* I2C_FWD_H */
