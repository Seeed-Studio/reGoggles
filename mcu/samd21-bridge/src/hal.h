/*
 * hal — the SAMD21 side of the IO expander: 8 GPIO, 4 PWM, 4 ADC.
 *
 * This layer owns every direct register access. regs/ never touches a
 * peripheral register; it only calls this API. Nothing here is called from
 * the Wire interrupt except the cheap register reads/writes that do not
 * block (see SPEC §4.3: no ADC conversion in onRequest).
 */
#ifndef RG_HAL_H
#define RG_HAL_H

#include <Arduino.h>

namespace hal {

/* Safe state: every expanded pin an input with its pull-up enabled, PWM
 * duties 0. This is what a module with no host must look like. */
void gpio_safe(void);

void    gpio_apply_dir(uint8_t dir);   /* 1 = output */
void    gpio_apply_out(uint8_t out);   /* value on output pins; inputs keep pull-ups */
uint8_t gpio_dir(void);                /* read back from the port */
uint8_t gpio_out(void);
uint8_t gpio_in(void);

void    pwm_init(void);
void    pwm_set(unsigned ch, uint8_t duty);
uint8_t pwm_get(unsigned ch);

void     adc_init(void);
void     adc_poll(void);               /* converts ONE channel per call */
uint16_t adc_get(unsigned ch);

/* ── Interrupt aggregation (8 EIC sources -> PA15) ──────────────────
 * Every expanded GPIO is an EIC source: GPIO0..5 = PA16..PA21 =
 * EXTINT0..5, GPIO6/7 = PB22/PB23 = EXTINT6/7. Each line enables its
 * rising and/or falling edge independently. The first accepted edge
 * latches a sticky bit in INTFWD_SRC and pulls PA15 low (active-low,
 * level held); the host reads SRC, clears the bits it serviced, and the
 * last clear releases PA15 high. Safe state is forwarding disabled:
 * all eight pins plain inputs with pull-ups and PA15 an input, so the
 * shared PH6 net stays pulled high. */
void     intfwd_init(void);
void     intfwd_configure(uint8_t cfg);  /* RG_INTFWD_CFG_*             */
bool     intfwd_enabled(void);
uint8_t  intfwd_cfg(void);
void     intfwd_set_masks(uint8_t rise, uint8_t fall);
uint8_t  intfwd_rise(void);
uint8_t  intfwd_fall(void);
uint8_t  intfwd_src(void);               /* sticky pending source mask  */
uint8_t  intfwd_level(void);             /* live pin levels             */
uint32_t intfwd_count(void);
void     intfwd_clear_count(void);
uint8_t  intfwd_pulse_get(void);         /* reserved diagnostic         */
void     intfwd_pulse_set(uint8_t units);
void     intfwd_fire(uint8_t mask);      /* manual source bits          */
void     intfwd_clear(uint8_t mask);     /* W1C source bits             */
void     intfwd_service(void);           /* level-hold bookkeeping      */
uint8_t  intfwd_eic_cfg_byte(unsigned i);/* diagnostic: CONFIG[0] byte */
uint8_t  intfwd_eic_flag(void);          /* diagnostic: INTFLAG low    */

} /* namespace hal */

#endif /* RG_HAL_H */
