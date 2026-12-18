#include "py32f0xx.h"
#include "py32_proto.h"
#include "i2c_slave.h"
#include "sys.h"

#define ALIAS_ADDR      0x11        /* 7-bit, camera-2 seat on TWI1 */
#define WATCHDOG_MS     10          /* master-abandon detection window */

volatile struct slave_diag g_sdiag;

static volatile uint32_t g_last_i2c1_ms;
static volatile uint8_t  g_txn_live;
static volatile uint32_t g_txn_start_ms;
static volatile uint8_t  g_comp_dirty;

/* per-transaction state (I2C1 IRQ only) */
static uint8_t  g_reg_ptr;          /* 8-bit register pointer */
static uint8_t  g_rx_phase;         /* 0=want ptr, 2+=data */
static uint8_t  g_tx_active;
static uint16_t g_tx_idx;           /* increment offset from the parked base */

static void i2c1_pins_init(void)
{
    /* PA9 SCL, PA10 SDA: AF6, open-drain, high speed, pull-up */
    GPIOA->MODER &= ~((3u << (9 * 2)) | (3u << (10 * 2)));
    GPIOA->MODER |= (2u << (9 * 2)) | (2u << (10 * 2));
    GPIOA->OTYPER |= (1u << 9) | (1u << 10);
    GPIOA->OSPEEDR |= (3u << (9 * 2)) | (3u << (10 * 2));
    GPIOA->PUPDR &= ~((3u << (9 * 2)) | (3u << (10 * 2)));
    GPIOA->PUPDR |= (1u << (9 * 2)) | (1u << (10 * 2));
    GPIOA->AFR[1] &= ~((0xfu << ((9 - 8) * 4)) | (0xfu << ((10 - 8) * 4)));
    GPIOA->AFR[1] |= (6u << ((9 - 8) * 4)) | (6u << ((10 - 8) * 4));
}

static void i2c1_slave_start(void)
{
    /* CR1.ACK strictly AFTER PE is already 1 (bench 2026-11-10: a combined
     * store loses the ACK bit on the PE 0->1 transition — see SPEC.md). */
    I2C1->CR1 = I2C_CR1_SWRST;
    I2C1->CR1 = 0;
    I2C1->CR2 = 24u | I2C_CR2_ITERREN | I2C_CR2_ITEVTEN | I2C_CR2_ITBUFEN;
    I2C1->OAR1 = ALIAS_ADDR << 1;
    I2C1->CCR = 0;                        /* slave: master owns the clock */
    I2C1->TRISE = 25u;
    I2C1->CR1 = I2C_CR1_PE;
    (void)I2C1->CR1;
    I2C1->CR1 = I2C_CR1_PE | I2C_CR1_ACK;
}

/* Reset the address comparator after every transaction: this clone v1 IP
 * enters an ACK-EVERYTHING state after one addressed transaction (bench
 * 2026-11-10, LA-decoded: every foreign address ACKed, data 0xff, until
 * the peripheral state is reset). PE off/on resets it; ACK must be
 * re-armed in a separate store AFTER PE rises (M0 trap, doubly proven). */
static void i2c1_rearm(void)
{
    I2C1->CR1 = 0;
    I2C1->CR1 = I2C_CR1_PE;
    (void)I2C1->CR1;
    I2C1->CR1 = I2C_CR1_PE | I2C_CR1_ACK;
}

void slave_init(void)
{
    RCC->IOPENR |= RCC_IOPENR_GPIOAEN;
    RCC->APBENR1 |= RCC_APBENR1_I2C1EN;
    i2c1_pins_init();
    i2c1_slave_start();
    NVIC_SetPriority(I2C1_IRQn, 1);       /* below SysTick; µs-scale legal
                                           * stretching is fine on this bus
                                           * (SAMD21@0x21 proof) */
    NVIC_ClearPendingIRQ(I2C1_IRQn);
    NVIC_EnableIRQ(I2C1_IRQn);
}

/* ---- I2C1 IRQ ------------------------------------------------------ */

/* read auto-increment: once the pointer passes the image's park register it
 * stays there, so a burst drains consecutive bytes of one logical register
 * (the application parks on the FWD FIFO 0x3F for [stat,reslen,data...]) */
static uint8_t tx_reg(uint16_t idx)
{
    uint16_t r = (uint16_t)g_reg_ptr + idx;
    uint8_t park = slave_tx_park();
    if (park && g_reg_ptr <= park && r > park)
        r = park;
    return (uint8_t)r;
}

/* one received byte — shared by RXNE and receive-side BTF */
static void rx_byte(uint8_t d)
{
    g_last_i2c1_ms = g_ms;               /* activity stamp: a long burst is not idle */
    if (g_rx_phase == 0) {
        g_reg_ptr = d;
        g_rx_phase = 1;
        return;
    }
    slave_reg_write8(g_reg_ptr, d);
    if (g_rx_phase == 1) {
        g_rx_phase = 2;
        g_sdiag.wr_txn++;
    }
    if (!slave_rx_park(g_reg_ptr))       /* burst registers: every byte appends */
        g_reg_ptr++;
}

void I2C1_IRQHandler(void)
{
    uint32_t sr1 = I2C1->SR1;

    if (sr1 & I2C_SR1_ADDR) {
        uint32_t sr2 = I2C1->SR2;         /* read clears ADDR */
        I2C1->CR2 |= I2C_CR2_ITBUFEN;     /* re-arm buffer IRQs for this txn
                                           * (masked at last txn end / stray
                                           * TXE — see the storm guard below) */
        g_last_i2c1_ms = g_ms;
        g_txn_live = 1;
        g_txn_start_ms = g_ms;
        if (sr2 & I2C_SR2_TRA) {          /* master reads: we transmit */
            g_sdiag.rd_txn++;
            g_tx_active = 1;
            g_tx_idx = 0;
            slave_on_read_start();
            I2C1->DR = slave_reg_read8(g_reg_ptr);
            g_tx_idx = 1;
        } else {
            g_rx_phase = 0;
        }
        return;
    }

    if (sr1 & I2C_SR1_RXNE) {
        rx_byte((uint8_t)I2C1->DR);
        return;
    }

    if (sr1 & I2C_SR1_TXE) {
        if (g_tx_active) {
            g_last_i2c1_ms = g_ms;
            I2C1->DR = slave_reg_read8(tx_reg(g_tx_idx));
            g_tx_idx++;
        } else {
            /* STORM GUARD (never-die, fw 0.48): TXE lingering after a read
             * ended (master NACK/STOP cleared tx_active) re-enters this IRQ
             * forever with nothing to do — the main loop starves and the
             * bridge goes deaf until power cycle. Mask the buffer IRQ;
             * ADDR re-arms it for the next transaction. */
            I2C1->CR2 &= ~I2C_CR2_ITBUFEN;
        }
        return;
    }

    if (sr1 & I2C_SR1_BTF) {
        if (g_tx_active) {
            g_last_i2c1_ms = g_ms;
            I2C1->DR = slave_reg_read8(tx_reg(g_tx_idx));
            g_tx_idx++;
        } else {
            rx_byte((uint8_t)I2C1->DR);   /* BTF byte MUST
             * enter the register model — draining it lost one
             * staging byte under burst (bench 2026-11-11) */
        }
        return;
    }

    if (sr1 & I2C_SR1_STOPF) {
        (void)I2C1->SR1;
        I2C1->CR2 &= ~I2C_CR2_ITBUFEN;    /* txn over: no stray TXE storms */
        g_last_i2c1_ms = g_ms;
        g_tx_active = 0;
        g_txn_live = 0;
        g_rx_phase = 0;
        /* The comparator is reset right here, at the STOP. Between the STOP
         * and the reset the slave ACKs every address (the clone defect), so
         * this gap has to be as short as it can be. The host keeps
         * PY32_T_STOP_US of silence after each of its transactions: a START
         * inside the reset's blind time is lost. */
        i2c1_rearm();
        g_comp_dirty = 0;
        g_sdiag.rearms++;
        return;
    }

    uint32_t err = sr1 & (I2C_SR1_BERR | I2C_SR1_ARLO | I2C_SR1_OVR);
    if (err) {
        I2C1->SR1 &= ~err;
        if (err & I2C_SR1_BERR)
            g_sdiag.berr++;
        if (err & I2C_SR1_ARLO)
            g_sdiag.arlo++;
        if (err & I2C_SR1_OVR)
            g_sdiag.ovr++;
        g_comp_dirty = 1;                 /* deferred rearm (idle path) */
        g_last_i2c1_ms = g_ms;
        g_tx_active = 0;
        g_txn_live = 0;
    }
    if (sr1 & I2C_SR1_AF) {
        I2C1->SR1 &= ~I2C_SR1_AF;        /* normal end of a read; STOP still
                                          * arrives -> STOPF marks dirty */
        I2C1->CR2 &= ~I2C_CR2_ITBUFEN;   /* master NACKed: TXE may linger */
        g_last_i2c1_ms = g_ms;
        g_tx_active = 0;
        g_txn_live = 0;
    }
}

uint32_t slave_idle_ms(void)
{
    return g_txn_live ? 0u : (uint32_t)(g_ms - g_last_i2c1_ms);
}

/* ---- main-loop services --------------------------------------------- */

static void slave_recover(void)
{
    NVIC_DisableIRQ(I2C1_IRQn);
    i2c1_slave_start();
    g_txn_live = 0;
    g_tx_active = 0;
    g_rx_phase = 0;
    g_sdiag.recoveries++;
    NVIC_ClearPendingIRQ(I2C1_IRQn);
    NVIC_EnableIRQ(I2C1_IRQn);
}

static void watchdog(void)
{
    static uint32_t last_ms;
    if (g_ms == last_ms)
        return;
    last_ms = g_ms;
    if (!g_txn_live)
        return;
    if ((uint32_t)(g_ms - g_txn_start_ms) < WATCHDOG_MS)
        return;
    /* Master abandoned mid-transaction (drv engine ~3s abort leaves the
     * slave driving SDA low): SWRST + re-init releases the wire. */
    slave_recover();
}

/* Deaf-slave self-heal (bench 2026-11-16): an aborted upstream transfer can
 * leave I2C1 armed-but-not-ACKing with no live transaction — the 10ms
 * watchdog only fires mid-transaction, and the error paths above mark the
 * comparator dirty only when the peripheral *reports* an error. Two belts:
 *  1. canary: armed state (CR1/OAR1) verified every pass — one idle PE
 *     window repairs a lost ACK/address register;
 *  2. idle re-init: 60s with zero slave activity while armed -> full SWRST
 *     re-init (heals analog/comparator states whose registers look perfect
 *     — SWD-inspected after the 2026-11-16 wedge: CR1=PE|ACK, OAR1=0x22,
 *     yet 0x11 dead on the bus until power cycle). Normal operation never
 *     sees 60s of silence (the kernel polls while streaming); upstream
 *     masters retry anyway. */
static void slave_health(void)
{
    static uint32_t last_heal_ms;
    int broken = (I2C1->CR1 != (I2C_CR1_PE | I2C_CR1_ACK)) ||
                 (I2C1->OAR1 != (uint16_t)(ALIAS_ADDR << 1));
    int idle60 = (uint32_t)(g_ms - g_last_i2c1_ms) >= 60000u &&
                 (uint32_t)(g_ms - last_heal_ms) >= 60000u;
    if (!broken && !idle60)
        return;
    last_heal_ms = g_ms;
    slave_recover();
}

/* Comparator hygiene, backstop path. The clone IP's address comparator ACKs
 * EVERYTHING after one addressed transaction, so it is reset at every STOP
 * (the IRQ handler). Only the error flags (BERR / ARLO / OVR — a repeated
 * START may still be on its way) leave it dirty for the main loop.
 *
 * History, so that it is not walked again:
 *  - 2026-11-10: rearming at every STOPF lost the next byte under burst.
 *    The cause was not isolated back then (the host also wrote CR1 = PE|ACK
 *    in one store in that era — the trap below); the answer was "rearm only
 *    after 2 ms of idle".
 *  - 2026-12-09: with the 2 ms rule the reset landed at an arbitrary moment
 *    1-2 ms after the last byte (ms-tick truncation), and a host START
 *    racing it was lost 1.7 % of the time — trace-proven by moving the
 *    threshold to 4 ticks: the failures moved to 3-4 ms. The idle rule also
 *    left the slave ACKing foreign addresses for those 1-2 ms.
 * So: reset at the STOP, and the host guarantees PY32_T_STOP_US of silence
 * after each of its own transactions (the kernel driver enforces it). */
static void idle_rearm(void)
{
    if (!g_comp_dirty)
        return;
    if (g_txn_live || (uint32_t)(g_ms - g_last_i2c1_ms) < PY32_REARM_IDLE_MS)   /* busy, or not idle yet */
        return;
    NVIC_DisableIRQ(I2C1_IRQn);
    if (g_txn_live) {                            /* a START slipped in after the check */
        NVIC_EnableIRQ(I2C1_IRQn);
        return;
    }
    i2c1_rearm();
    g_comp_dirty = 0;
    g_sdiag.rearms++;
    NVIC_ClearPendingIRQ(I2C1_IRQn);
    NVIC_EnableIRQ(I2C1_IRQn);
}

void slave_service(void)
{
    watchdog();
    slave_health();
    idle_rearm();
}
