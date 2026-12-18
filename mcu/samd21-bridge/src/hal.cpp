#include "hal.h"

#include <samd21_proto.h>

/* Pin map from the MODULE2 netlist census (SPEC §1). */
static const struct { uint8_t group, pin; } gpio_map[8] = {
	{ 0, 16 }, { 0, 17 }, { 0, 18 }, { 0, 19 },   /* PA16..PA19 */
	{ 0, 20 }, { 0, 21 },                         /* PA20, PA21 */
	{ 1, 22 }, { 1, 23 },                         /* PB22, PB23 */
};

static uint8_t  pwm_duty[4];
static uint16_t adc_cache[4];

/* 48 MHz / 8 prescale, period 6000 -> ~1 kHz on the TCC channels. */
#define PWM_PER 5999u

namespace hal {

/* ── GCLK ─────────────────────────────────────────────────────────────
 * SAMD21 trap: back-to-back CLKCTRL writes are silently dropped; wait for
 * GCLK SYNCBUSY between them or the peripheral hangs on register sync
 * forever (bench-verified with TCC0). */
static void gclk_enable(unsigned id)
{
	while (GCLK->STATUS.bit.SYNCBUSY) ;
	GCLK->CLKCTRL.reg = GCLK_CLKCTRL_ID(id) |
			    GCLK_CLKCTRL_GEN_GCLK0 | GCLK_CLKCTRL_CLKEN;
	while (GCLK->STATUS.bit.SYNCBUSY) ;
}

/* ── GPIO ─────────────────────────────────────────────────────────────── */
void gpio_apply_dir(uint8_t d)
{
	/* While aggregation is enabled the EIC owns all eight pads: writing
	 * PMUXEN=0 here would detach the interrupt routes. The host keeps
	 * reading GPIO_DIR as 0 until it disables forwarding. */
	if (intfwd_enabled())
		return;

	for (int i = 0; i < 8; i++) {
		PortGroup *g = &PORT->Group[gpio_map[i].group];
		uint32_t m = 1u << gpio_map[i].pin;

		g->PINCFG[gpio_map[i].pin].bit.PMUXEN = 0;
		if (d & (1u << i)) {
			g->DIRSET.reg = m;
			/* INEN stays enabled on outputs: PORT->IN only reflects
			 * the pad while the input buffer is on, and SPEC §4.1
			 * promises an output pin reads back its own level. */
			g->PINCFG[gpio_map[i].pin].bit.INEN = 1;
			g->PINCFG[gpio_map[i].pin].bit.PULLEN = 0;
			g->OUTCLR.reg = m;              /* outputs start low */
		} else {
			g->DIRCLR.reg = m;
			g->PINCFG[gpio_map[i].pin].bit.INEN = 1;
			g->PINCFG[gpio_map[i].pin].bit.PULLEN = 1;
			g->OUTSET.reg = m;              /* pull-up */
		}
	}
}

void gpio_apply_out(uint8_t o)
{
	/* The OUT latch is dual-purpose: output value AND pull direction
	 * (PULLEN uses OUT: 1 = pull-up). Drive the value only on pins that
	 * are outputs; force OUT=1 on inputs so the pull-up stays a pull-up
	 * (SPEC §4: inputs idle high). */
	for (int i = 0; i < 8; i++) {
		PortGroup *g = &PORT->Group[gpio_map[i].group];
		uint32_t m = 1u << gpio_map[i].pin;
		bool is_out = (g->DIR.reg & m) != 0;

		if (is_out ? ((o & (1u << i)) != 0) : true)
			g->OUTSET.reg = m;
		else
			g->OUTCLR.reg = m;
	}
}

uint8_t gpio_dir(void)
{
	uint8_t d = 0;
	for (int i = 0; i < 8; i++)
		if (PORT->Group[gpio_map[i].group].DIR.reg & (1u << gpio_map[i].pin))
			d |= (uint8_t)(1u << i);
	return d;
}

uint8_t gpio_out(void)
{
	uint8_t o = 0;
	for (int i = 0; i < 8; i++)
		if (PORT->Group[gpio_map[i].group].OUT.reg & (1u << gpio_map[i].pin))
			o |= (uint8_t)(1u << i);
	return o;
}

uint8_t gpio_in(void)
{
	uint8_t v = 0;
	for (int i = 0; i < 8; i++)
		if (PORT->Group[gpio_map[i].group].IN.reg & (1u << gpio_map[i].pin))
			v |= (uint8_t)(1u << i);
	return v;
}

void gpio_safe(void)
{
	gpio_apply_dir(0x00);
}

/* ── PWM ──────────────────────────────────────────────────────────────
 * PA10/PA11 = TCC1 CC0/CC1 (pin function E), PA12 = TCC0/WO[6] fed by
 * CC[2] (pin function F), PA14 = TC3/WO[0] (pin function E).
 * These pins carry other primary functions in the arduino_zero variant
 * table, so analogWrite() would not reach them. */
void pwm_init(void)
{
	gclk_enable(GCLK_CLKCTRL_ID_TCC0_TCC1_Val);
	gclk_enable(GCLK_CLKCTRL_ID_TCC2_TC3_Val);
	PM->APBCMASK.reg |= PM_APBCMASK_TCC0 | PM_APBCMASK_TCC1 | PM_APBCMASK_TC3;

	/* PA10/PA11 -> E (4) = TCC1/WO[0]/WO[1]; PA12 -> F (5) = TCC0/WO[6]
 * (fed by CC[2] through the output matrix); PA14 -> E (4) = TC3/WO[0].
 * PMUX enc: A=0..G=6. Logic-analyser bench 2026-12-04: with PA10/PA11 on
 * F they land on TCC0/WO[2]/WO[3] instead — WO[2] then shows CC[2] (PWM2's
 * duty) and WO[3] is never written, so PWM1 idles low. E is the TCC1
 * route for these two pins. */
	PORT->Group[0].PMUX[10 >> 1].reg = PORT_PMUX_PMUXE(4) | PORT_PMUX_PMUXO(4);
	PORT->Group[0].PMUX[12 >> 1].reg = PORT_PMUX_PMUXE(5);
	PORT->Group[0].PMUX[14 >> 1].reg =
		(PORT->Group[0].PMUX[14 >> 1].reg & ~PORT_PMUX_PMUXE(0xF)) |
		PORT_PMUX_PMUXE(4);
	PORT->Group[0].PINCFG[10].bit.PMUXEN = 1;
	PORT->Group[0].PINCFG[11].bit.PMUXEN = 1;
	PORT->Group[0].PINCFG[12].bit.PMUXEN = 1;
	PORT->Group[0].PINCFG[14].bit.PMUXEN = 1;

	for (int t = 0; t < 2; t++) {
		Tcc *tcc = (t == 0) ? TCC0 : TCC1;
		tcc->CTRLA.bit.ENABLE = 0;
		while (tcc->SYNCBUSY.reg) ;
		tcc->CTRLA.reg = TCC_CTRLA_PRESCALER_DIV8;
		tcc->WAVE.reg = TCC_WAVE_WAVEGEN_NPWM;
		while (tcc->SYNCBUSY.reg) ;
		tcc->PER.reg = PWM_PER;
		int ncc = (t == 0) ? TCC0_CC_NUM : TCC1_CC_NUM;
		for (int c = 0; c < ncc; c++)
			tcc->CC[c].reg = 0;
		while (tcc->SYNCBUSY.reg) ;
		tcc->CTRLA.bit.ENABLE = 1;
		while (tcc->SYNCBUSY.reg) ;
	}

	/* TC3 on PA14: 8-bit PWM, 48 MHz / 64 -> ~2.9 kHz. */
	TC3->COUNT8.CTRLA.bit.ENABLE = 0;
	while (TC3->COUNT8.STATUS.bit.SYNCBUSY) ;
	TC3->COUNT8.CTRLA.reg = TC_CTRLA_MODE_COUNT8 | TC_CTRLA_PRESCALER_DIV64 |
				TC_CTRLA_WAVEGEN_NPWM;
	while (TC3->COUNT8.STATUS.bit.SYNCBUSY) ;
	TC3->COUNT8.PER.reg = 255;
	TC3->COUNT8.CC[0].reg = 0;
	while (TC3->COUNT8.STATUS.bit.SYNCBUSY) ;
	TC3->COUNT8.CTRLA.bit.ENABLE = 1;
	while (TC3->COUNT8.STATUS.bit.SYNCBUSY) ;

	for (int i = 0; i < 4; i++)
		pwm_duty[i] = 0;
}

void pwm_set(unsigned ch, uint8_t duty)
{
	if (ch > 3)
		return;

	pwm_duty[ch] = duty;
	uint32_t cc = ((uint32_t)duty * (PWM_PER + 1)) >> 8;

	switch (ch) {
	case 0: TCC1->CC[0].reg = cc; while (TCC1->SYNCBUSY.reg) ; break;
	case 1: TCC1->CC[1].reg = cc; while (TCC1->SYNCBUSY.reg) ; break;
	case 2: TCC0->CC[2].reg = cc; while (TCC0->SYNCBUSY.reg) ; break;
	case 3: TC3->COUNT8.CC[0].reg = duty;
		while (TC3->COUNT8.STATUS.bit.SYNCBUSY) ; break;
	}
}

uint8_t pwm_get(unsigned ch)
{
	return ch > 3 ? 0 : pwm_duty[ch];
}

/* ── ADC ──────────────────────────────────────────────────────────────
 * Background sweep, one channel per loop pass: a blocking conversion inside
 * onRequest would exceed the master's timeout (SPEC §4.3). */
void adc_init(void)
{
	/* The core enables the ADC generic clock lazily on the first
	 * analogRead(). Enable it here, before any conversion, so the clock is
	 * guaranteed to be running: a conversion started without it never
	 * raises RESRDY and analogRead() spins forever (bench-caught when the
	 * app is entered from the bootloader). */
	while (GCLK->STATUS.bit.SYNCBUSY) ;
	GCLK->CLKCTRL.reg = GCLK_CLKCTRL_ID(GCLK_CLKCTRL_ID_ADC_Val) |
			    GCLK_CLKCTRL_GEN_GCLK0 | GCLK_CLKCTRL_CLKEN;
	while (GCLK->STATUS.bit.SYNCBUSY) ;
	PM->APBCMASK.reg |= PM_APBCMASK_ADC;

	analogReadResolution(12);
	for (int i = 0; i < 4; i++)
		adc_cache[i] = 0;
}

void adc_poll(void)
{
	static uint8_t ch = 0;

	adc_cache[ch] = (uint16_t)analogRead(A0 + ch);
	ch = (uint8_t)((ch + 1) & 3);
}

uint16_t adc_get(unsigned ch)
{
	return ch > 3 ? 0 : adc_cache[ch];
}

/* ── Interrupt aggregation: 8 EIC sources -> PA15 ────────────────────────
 * GPIO0..5 = PA16..PA21 = EXTINT0..5 and GPIO6/7 = PB22/PB23 = EXTINT6/7.
 * Every line has independent rising/falling enables. An accepted edge sets
 * its sticky bit in s_src and pulls PA15 low; the host reads INTFWD_SRC,
 * services the line, then writes the bit back to clear it. PA15 is released
 * high only when no source bit remains, which makes the PH6 line a true
 * level interrupt rather than a pulse the host could miss.
 *
 * The EIC has a single NVIC vector. Everything in the handler is a few
 * register accesses plus an 8-bit OR; the host-side clear drives the
 * release from the I2C ISR (or loop() if a bit is cleared elsewhere). */
#define INTFWD_PIN        15       /* PA15 = aggregate output             */
#define INTFWD_GROUP      0

static uint8_t  s_cfg = RG_INTFWD_CFG_ACTLO;   /* PH6 idles high */
static uint8_t  s_pulse = RG_INTFWD_PULSE_DEFAULT;
static uint8_t  s_rise;
static uint8_t  s_fall;
static volatile uint8_t  s_src;
static volatile uint32_t s_count;
static volatile bool     s_asserted;

static inline bool intfwd_on(void)
{
	return (s_cfg & RG_INTFWD_CFG_EN) != 0;
}

static inline void out_drive(bool active)
{
	PortGroup *g = &PORT->Group[INTFWD_GROUP];
	uint32_t m = 1u << INTFWD_PIN;
	bool high = (s_cfg & RG_INTFWD_CFG_ACTLO) ? !active : active;

	if (high)
		g->OUTSET.reg = m;
	else
		g->OUTCLR.reg = m;
	s_asserted = active;
}

static void out_input(void)
{
	PortGroup *g = &PORT->Group[INTFWD_GROUP];
	uint32_t m = 1u << INTFWD_PIN;

	g->PINCFG[INTFWD_PIN].bit.PMUXEN = 0;
	g->DIRCLR.reg = m;
	g->PINCFG[INTFWD_PIN].bit.INEN = 1;
	g->PINCFG[INTFWD_PIN].bit.PULLEN = 1;
	g->OUTSET.reg = m;             /* pull-up keeps the PH6 net high */
	s_asserted = false;
}

static void out_output(void)
{
	PortGroup *g = &PORT->Group[INTFWD_GROUP];
	uint32_t m = 1u << INTFWD_PIN;

	g->PINCFG[INTFWD_PIN].bit.PMUXEN = 0;
	g->PINCFG[INTFWD_PIN].bit.INEN = 1;   /* output level readable in IN */
	g->PINCFG[INTFWD_PIN].bit.PULLEN = 0;
	if (s_cfg & RG_INTFWD_CFG_ACTLO)
		g->OUTSET.reg = m;            /* latch idle level before DIRSET */
	else
		g->OUTCLR.reg = m;
	g->DIRSET.reg = m;
	s_asserted = false;
}

/* Put one expanded pin on peripheral function A (EIC) as an input with a
 * pull-up. This bypasses the Arduino variant table on purpose: the custom
 * variant marks PB22/PB23 as EXTERNAL_INT_NONE, but the silicon routes
 * EXTINT6/7 there. */
static void pin_eic(unsigned i)
{
	PortGroup *g = &PORT->Group[gpio_map[i].group];
	uint8_t pin = gpio_map[i].pin;
	uint8_t idx = pin >> 1;

	if (pin & 1)
		g->PMUX[idx].bit.PMUXO = 0;
	else
		g->PMUX[idx].bit.PMUXE = 0;
	g->PINCFG[pin].bit.PMUXEN = 1;
	g->PINCFG[pin].bit.INEN = 1;
	g->PINCFG[pin].bit.PULLEN = 1;
	g->OUTSET.reg = 1u << pin;
	g->DIRCLR.reg = 1u << pin;
}

static void pin_gpio_input(unsigned i)
{
	PortGroup *g = &PORT->Group[gpio_map[i].group];
	uint8_t pin = gpio_map[i].pin;

	g->PINCFG[pin].bit.PMUXEN = 0;
	g->DIRCLR.reg = 1u << pin;
	g->PINCFG[pin].bit.INEN = 1;
	g->PINCFG[pin].bit.PULLEN = 1;
	g->OUTSET.reg = 1u << pin;
}

static uint32_t eic_sense_cfg(void)
{
	uint32_t v = 0;

	for (unsigned i = 0; i < 8; i++) {
		bool r = (s_rise & (1u << i)) != 0;
		bool f = (s_fall & (1u << i)) != 0;
		uint32_t sense;

		if (r && f)
			sense = EIC_CONFIG_SENSE0_BOTH_Val;
		else if (r)
			sense = EIC_CONFIG_SENSE0_RISE_Val;
		else if (f)
			sense = EIC_CONFIG_SENSE0_FALL_Val;
		else
			sense = EIC_CONFIG_SENSE0_NONE_Val;
		/* CMSIS places SENSE1 at bit 4, SENSE2 at bit 8, ...: the
		 * fields are 4 bits apart even though only 3 bits are used.
		 * A 3-bit stride silently writes the neighbouring channel
		 * (bench 2026-12-16: mask bit3 armed channel2 and stormed). */
		v |= sense << (4 * i);
	}
	return v;
}

static void src_eic_apply(void)
{
	EIC->CTRL.bit.ENABLE = 0;
	while (EIC->STATUS.bit.SYNCBUSY) ;
	EIC->CONFIG[0].reg = eic_sense_cfg();
	EIC->INTFLAG.reg = EIC_INTFLAG_EXTINT(0xFF);
	EIC->CTRL.bit.ENABLE = 1;
	while (EIC->STATUS.bit.SYNCBUSY) ;
}

static void src_eic_off(void)
{
	EIC->INTENCLR.reg = EIC_INTENSET_EXTINT(0xFF);
	EIC->CTRL.bit.ENABLE = 0;
	while (EIC->STATUS.bit.SYNCBUSY) ;
	NVIC_DisableIRQ(EIC_IRQn);
	EIC->INTFLAG.reg = EIC_INTFLAG_EXTINT(0xFF);

	for (unsigned i = 0; i < 8; i++)
		pin_gpio_input(i);
}

static void src_eic_on(void)
{
	gclk_enable(GCLK_CLKCTRL_ID_EIC_Val);
	PM->APBAMASK.reg |= PM_APBAMASK_EIC;

	for (unsigned i = 0; i < 8; i++)
		pin_eic(i);

	EIC->CTRL.bit.ENABLE = 0;
	while (EIC->STATUS.bit.SYNCBUSY) ;
	EIC->CONFIG[0].reg = eic_sense_cfg();
	EIC->INTFLAG.reg = EIC_INTFLAG_EXTINT(0xFF);
	EIC->INTENSET.reg = EIC_INTENSET_EXTINT(0xFF);
	EIC->CTRL.bit.ENABLE = 1;
	while (EIC->STATUS.bit.SYNCBUSY) ;

	/* The I2C slave is raised to priority 0 in i2c_begin()/i2c_reinit();
	 * the EIC sits one step lower (1). A pin that keeps toggling can then
	 * never starve the slave and hold SCL stretched. The I2C ISR still
	 * cannot be preempted by the EIC, so the 4-byte counter burst cannot
	 * tear. */
	NVIC_SetPriority(EIC_IRQn, 1);
	NVIC_ClearPendingIRQ(EIC_IRQn);
	NVIC_EnableIRQ(EIC_IRQn);
}

extern "C" void EIC_Handler(void)
{
	uint8_t f = (uint8_t)(EIC->INTFLAG.reg & 0xFFu);

	if (!f)
		return;

	EIC->INTFLAG.reg = f;          /* write 1s clears the latched edges */
	s_src |= f;
	for (uint8_t n = f; n; n &= (uint8_t)(n - 1))
		s_count++;
	if (intfwd_on())
		out_drive(true);
}

void intfwd_init(void)
{
	s_cfg = RG_INTFWD_CFG_ACTLO;
	s_pulse = RG_INTFWD_PULSE_DEFAULT;
	s_rise = 0;
	s_fall = 0;
	s_src = 0;
	s_count = 0;
	s_asserted = false;

	/* The EIC APB clock must be on before any EIC register access: an
	 * access with the clock gated hangs the bus. Enabling it at boot is
	 * harmless and makes src_eic_off() safe. */
	gclk_enable(GCLK_CLKCTRL_ID_EIC_Val);
	PM->APBAMASK.reg |= PM_APBAMASK_EIC;
	src_eic_off();
	out_input();
}

void intfwd_configure(uint8_t cfg)
{
	bool was_on = intfwd_on();
	bool now_on = (cfg & RG_INTFWD_CFG_EN) != 0;
	bool act_changed = ((s_cfg ^ cfg) & RG_INTFWD_CFG_ACTLO) != 0;

	s_cfg = cfg & (RG_INTFWD_CFG_EN | RG_INTFWD_CFG_ACTLO);

	if (!now_on) {
		if (was_on)
			src_eic_off();
		out_input();
		return;
	}

	if (!was_on) {
		/* Drive the idle level before turning the output on, so enabling
		 * never produces an edge the V861 could mistake for an event. */
		out_output();
		src_eic_on();
		/* Switching pads to the EIC function can produce a one-off
		 * transient on a fixture. The I2C ISR cannot be preempted by
		 * the EIC (same priority), so every flag raised during this
		 * call is still in INTFLAG: discard it and start clean. */
		EIC->INTFLAG.reg = EIC_INTFLAG_EXTINT(0xFF);
		s_src = 0;
		out_drive(false);
		return;
	}

	if (act_changed)
		out_drive(s_src != 0);
}

bool intfwd_enabled(void)
{
	return intfwd_on();
}

uint8_t intfwd_cfg(void)
{
	return s_cfg;
}

void intfwd_set_masks(uint8_t rise, uint8_t fall)
{
	s_rise = rise;
	s_fall = fall;
	if (intfwd_on())
		src_eic_apply();
}

uint8_t intfwd_rise(void)
{
	return s_rise;
}

uint8_t intfwd_fall(void)
{
	return s_fall;
}

uint8_t intfwd_src(void)
{
	return s_src;
}

uint8_t intfwd_level(void)
{
	return gpio_in();
}

uint32_t intfwd_count(void)
{
	return s_count;
}

void intfwd_clear_count(void)
{
	s_count = 0;
}

uint8_t intfwd_pulse_get(void)
{
	return s_pulse;
}

void intfwd_pulse_set(uint8_t units)
{
	s_pulse = units;
}

void intfwd_fire(uint8_t mask)
{
	if (!intfwd_on())
		return;

	mask &= 0xFFu;
	if (!mask)
		return;

	s_src |= mask;
	for (uint8_t n = mask; n; n &= (uint8_t)(n - 1))
		s_count++;
	out_drive(true);
}

void intfwd_clear(uint8_t mask)
{
	s_src &= (uint8_t)~mask;
	if (intfwd_on())
		out_drive(s_src != 0);
}

uint8_t intfwd_eic_cfg_byte(unsigned i)
{
	return (uint8_t)(EIC->CONFIG[0].reg >> (8 * i));
}

uint8_t intfwd_eic_flag(void)
{
	return (uint8_t)(EIC->INTFLAG.reg & 0xFFu);
}

void intfwd_service(void)
{
	if (!intfwd_on())
		return;
	if (s_asserted != (s_src != 0))
		out_drive(s_src != 0);
}

} /* namespace hal */