/*
 * py32-i2c-proxy — camera-2 I2C forward bridge for reGoggles EVT2
 * fw 0.50: the application half. It runs from slot A or slot B behind the
 * bootloader (boot_main.c); layout, image format and the register map are
 * defined once in py32_proto.h.
 *
 *   V881 TWI1 ── PA9/PA10 [I2C1 slave @0x11: FWD mailbox, never stretches]
 *                          └─ main loop: mailbox GO -> [I2C2 master @400k,
 *                             PA2/PA3] -> local segment (sensor native 0x10)
 *
 * Mailbox protocol (fw 0.3..0x4C, unchanged — the kernel side is a port of
 * the samd21_fwd_xfer adapter, see mcu/samd21-bridge/SPEC.md §3.2):
 *   0x00 ID (own address)  0x01 VERSION
 *   0x38 FWD_TGT  0x39 FWD_WCNT (write clears buf)  0x3A FWD_RCNT  0x3B FWD_WBUF
 *   0x3C FWD_GO (0x5A arms; runs in MAIN LOOP, never in the slave ISR)
 *   0x3D FWD_STAT (b0 BUSY b1 DONE b2 ERR)  0x3E FWD_RESLEN
 *   0x3F FWD_RBUF (read FIFO; read pointer PARKS here for [stat,reslen,data]
 *   in one combined transfer)
 * WBUF/RBUF pointers park (burst-friendly); every other reg auto-increments.
 * Diag page: 0xF0 uptime lo/hi, 0xF2 fwd_ok lo/hi, 0xF4 fwd_err,
 * 0xF5 recoveries, 0xF6/0xF7 wr/rd txn counts, 0xF8 reset cause, 0xF9 I2C2
 * bus rescues; 0x10-0x15 are new in 0.50 (see py32_proto.h).
 * 0x20-0x2B: the chip's 96-bit unique ID, straight from UID_BASE (0x53).
 * Host reset: write 0x5A to 0xFE. IWDG ~2s backstop feeds in the main loop.
 *
 * Why mailbox and not a live alias: the sunxi drv-mode engine tolerates
 * only ~1ms of slave clock stretching (M1 bench 2026-11-10) and its abort
 * leaves the v1 slave driving SDA mid-byte — the whole bus phantom-ACKs.
 * A register-file slave answers from RAM instantly (zero stretching, zero
 * wedges), and the sensor keeps its NATIVE address on the forwarded bus
 * (kernel registers an i2c adapter for it — no address rewriting here).
 *
 * Abort watchdog (kept from M2): transaction pending >10ms without clock
 * progress -> master abandoned -> I2C1 SWRST + re-init, release the wire.
 */

#include "py32f0xx.h"
#include <stddef.h>
#include "py32_proto.h"
#include "sys.h"
#include "i2c_slave.h"
#include "flash.h"
#include "boot_meta.h"

#ifndef APP_SLOT_BASE
#error "APP_SLOT_BASE comes from the linker choice (link/app_a.ld or link/app_b.ld)"
#endif

/* protocol v2 cap 64: the vin cci continuous-write helper sends 2+32B
 * sensor messages — the SAMD21-era 31 cap rejected them with EOPNOTSUPP
 * BEFORE any mailbox traffic (bench 2026-11-11: no instrumentation logs,
 * no fwd counter movement, first long table run aborts). */
#define FWD_MAX         31

/* ---- shared state (ISR <-> main) ---------------------------------- */

/* mailbox */
static volatile uint8_t  g_fwd_tgt;
static volatile uint8_t  g_fwd_wcnt;
static volatile uint8_t  g_fwd_rcnt;
static volatile uint8_t  g_fwd_wbuf[FWD_MAX];
static volatile uint8_t  g_fwd_wfill;
static volatile uint8_t  g_fwd_go;      /* 0x5A armed by ISR, cleared by main */
static volatile uint8_t  g_fwd_stat;    /* b0 BUSY b1 DONE b2 ERR */
static volatile uint8_t  g_fwd_reslen;
static volatile uint8_t  g_fwd_rbuf[FWD_MAX];
static volatile uint8_t  g_fwd_rpos;

#define BATCH_CAP      560         /* 525-entry FAE table + headroom,
                                     * 3 bytes per entry (reg_hi, reg_lo, val) */
/* batch-replay collector: the 525-reg FAE table died register-at-a-time
 * (bench 2026-11-10: fwd_ok=10/fwd_err=112 under burst) — stream the whole
 * table into RAM through parked burst writes, then ONE replay GO runs it
 * at I2C2-local speed with the master out of the loop. */
static volatile uint8_t  g_batch_buf[BATCH_CAP * 3];
static volatile uint16_t g_batch_len;        /* bytes collected */
static volatile uint8_t  g_batch_mode;       /* 1 = collecting */
static volatile uint16_t g_batch_played;

/* diag */
static volatile uint16_t g_fwd_ok;
static volatile uint16_t g_fwd_err;
static volatile uint8_t  g_bus_recov;     /* I2C2 9-clock stuck-bus rescues */

/* GO dedup: v3 auto-arm fires on the last staging byte, then the kernel
 * driver STILL sends its explicit [0x3C 0x5A] — without dedup every fwd op
 * executed TWICE on the local bus (reads harmless, writes double-fired).
 * Any staging write marks dirty; arming clears it; a GO with no dirty
 * staging is the redundant partner and is ignored. */
static volatile uint8_t  g_stage_dirty;

/* boot/confirm housekeeping (main loop) */
static volatile uint8_t  g_req;               /* 0x0A command from the ISR */
static uint32_t          g_last_s;
static uint8_t           g_confirmed;

/* ---- register model ------------------------------------------------ */

void slave_on_read_start(void)
{
    g_fwd_rpos = 0;                      /* every read TRANSACTION restarts
                                          * the result FIFO: a poll that
                                          * straddles BUSY->DONE pops bytes
                                          * mid-flight; the final read must
                                          * always get the full window from
                                          * the top (bench 2026-11-10) */
}

uint8_t slave_tx_park(void)
{
    return 0x3f;                         /* [stat,reslen,data...] in one read */
}

int slave_rx_park(uint8_t r)
{
    return r == 0x3b || r == 0x43;       /* WBUF + BATCH_WBUF: a burst appends
                                          * every byte (kernel batch_write streams
                                          * [0x43, <=30B] chunks) */
}

uint8_t slave_reg_read8(uint8_t r)
{
    uint8_t v;
    if (sys_reg_read8(r, 0, &v))
        return v;
    if (r >= PY32_REG_UID && r < PY32_REG_UID + 12u)
        return ((const uint8_t *)UID_BASE)[r - PY32_REG_UID];
    if (r == 0x3d)
        return g_fwd_stat;
    if (r == 0x3e)
        return g_fwd_reslen;
    if (r == 0x3f) {                        /* read FIFO at the park point.
                                             * NEVER pop while BUSY: the host
                                             * polls [stat,reslen,data...] as
                                             * ONE combined read every round —
                                             * busy polls would drain the FIFO
                                             * and the final DONE read returns
                                             * 0xff (bench 2026-11-10: manual
                                             * single reads real, kernel-path
                                             * reads all 0xff). */
        uint8_t out = 0xff;
        if (!(g_fwd_stat & 0x01) &&
            g_fwd_rpos < g_fwd_reslen && g_fwd_rpos < FWD_MAX) {
            out = g_fwd_rbuf[g_fwd_rpos];
            g_fwd_rpos++;
        }
        return out;
    }
    if (r == 0x40)
        return g_batch_mode;
    if (r == 0x41)
        return (uint8_t)(g_batch_len / 3u);          /* entries lo */
    if (r == 0x42)
        return (uint8_t)((g_batch_len / 3u) >> 8);   /* entries hi */
    if (r == PY32_REG_REARMS)
        return g_sdiag.rearms;
    if (r == PY32_REG_BERR)
        return g_sdiag.berr;
    if (r == PY32_REG_ARLO)
        return g_sdiag.arlo;
    if (r == PY32_REG_OVR)
        return g_sdiag.ovr;
    if (r == PY32_REG_WD_BOOTS)
        return (uint8_t)g_br->wd_boots;
    if (r == PY32_REG_LAST_RUN_S)
        return g_br->last_run_s;
    if (r == 0xf0)
        return (uint8_t)(g_ms / 1000u);
    if (r == 0xf1)
        return (uint8_t)((g_ms / 1000u) >> 8);
    if (r == 0xf2)
        return (uint8_t)g_fwd_ok;
    if (r == 0xf3)
        return (uint8_t)(g_fwd_ok >> 8);
    if (r == 0xf4)
        return (uint8_t)g_fwd_err;
    if (r == 0xf5)
        return g_sdiag.recoveries;
    if (r == 0xf6)
        return (uint8_t)g_sdiag.wr_txn;
    if (r == 0xf7)
        return (uint8_t)g_sdiag.rd_txn;
    if (r == 0xf8)
        return g_reset_cause;                /* fw 0.4C location, kept; also at 0x09 */
    if (r == 0xf9)
        return g_bus_recov;
    return 0xff;                            /* undefined reads 0xFF (spec) */
}

void slave_reg_write8(uint8_t r, uint8_t v)
{
    /* Never-die guard: staging while an op executes would tear the buffers
     * the main loop is reading. The kernel driver serializes with its own
     * mutex, but the mailbox must survive ANY host behavior (stress law). */
    if (r >= 0x38 && r <= 0x43 && (g_fwd_stat & 0x01))
        return;

    switch (r) {
    case 0x38:
        g_fwd_tgt = v & 0x7f;
        g_stage_dirty = 1;
        break;
    case 0x39:
        g_fwd_wcnt = (v > FWD_MAX) ? FWD_MAX : v;
        g_fwd_wfill = 0;                    /* writing WCNT clears the buffer */
        g_stage_dirty = 1;
        break;
    case 0x3a:
        g_fwd_rcnt = (v > FWD_MAX) ? FWD_MAX : v;
        g_stage_dirty = 1;
        if (g_fwd_wcnt == 0 && g_fwd_wfill == 0)
            goto arm;                       /* pure read staged: arm now */
        break;
    case 0x3b:                              /* WBUF: append, pointer parks */
        if (g_fwd_wfill < FWD_MAX)
            g_fwd_wbuf[g_fwd_wfill++] = v;
        g_stage_dirty = 1;
        /* protocol v3 auto-arm: staging complete == GO (drops one whole
         * master transaction per forwarded op — owner: "i2c1 上发了很多
         * 才扫描一个地址" 2026-11-11). Manual 0x3C still works. */
        if (g_fwd_wfill == g_fwd_wcnt)
            goto arm;
        break;
    case 0x3c:
        if (v == 0x5a && g_stage_dirty) {   /* GO dedup: the kernel's explicit
                                             * GO after v3 auto-arm is the
                                             * redundant partner — without the
                                             * dirty check every fwd op ran
                                             * TWICE on the local bus */
arm:                                       /* shared auto-arm entry (the GO
                                             * key lands here; auto-arm jumps
                                             * in from reg 0x3B/0x3A). Mark
                                             * BUSY right in the ISR — the kernel's first
                                             * poll may land in the window
                                             * before the main loop wakes,
                                             * and a stale DONE reads as a
                                             * false ACK (bench 2026-11-10:
                                             * manual cycles clean, rapid-fire
                                             * scans random) */
            g_stage_dirty = 0;
            g_fwd_rpos = 0;
            g_fwd_stat = 0x01;
            g_fwd_go = 1;
        }
        break;
    case 0x40:                             /* BATCH_CTRL */
        if (v == 0x01) {                   /* start collecting */
            g_batch_len = 0;
            g_batch_played = 0;
            g_batch_mode = 1;
        } else if (v == 0x5a && g_batch_mode) {   /* replay */
            g_batch_mode = 0;
            g_fwd_rpos = 0;
            g_fwd_reslen = 0;
            g_fwd_stat = 0x01;             /* BUSY (same poll path) */
            g_fwd_go = 2;                  /* 2 = batch replay job */
        }
        break;
    case 0x41:                             /* BATCH_LEN lo/hi (read-side) */
    case 0x42:
        break;
    case 0x43:                             /* BATCH_WBUF: append, parks */
        if (g_batch_mode &&
            g_batch_len + 1u < sizeof(g_batch_buf))
            g_batch_buf[g_batch_len++] = v;
        break;
    case PY32_REG_CMD:                     /* stay / confirm / rollback: the
                                            * main loop does the flash work */
        g_req = v;
        break;
    case 0xfe:                             /* host reset command (0x5A key):
                                            * i2ctransfer -f -y 1 w2@0x11 0xfe 0x5a
                                            * — bridge reboots in ~ms, kernel
                                            * driver retries ride it out */
        if (v == 0x5a)
            NVIC_SystemReset();
        break;
    default:
        break;                              /* undefined writes ignored */
    }
}

/* ---- I2C2 master @ local segment (PA2/PA3 AF10) -------------------- */

static void i2c2_master_init(void)
{
    RCC->APBENR1 |= RCC_APBENR1_I2C2EN;

    GPIOA->MODER &= ~((3u << (2 * 2)) | (3u << (3 * 2)));
    GPIOA->MODER |= (2u << (2 * 2)) | (2u << (3 * 2));
    GPIOA->OTYPER |= (1u << 2) | (1u << 3);
    GPIOA->OSPEEDR |= (3u << (2 * 2)) | (3u << (3 * 2));
    GPIOA->PUPDR &= ~((3u << (2 * 2)) | (3u << (3 * 2)));
    GPIOA->PUPDR |= (1u << (2 * 2)) | (1u << (3 * 2));
    GPIOA->AFR[0] &= ~((0xfu << (2 * 4)) | (0xfu << (3 * 4)));
    /* AF11 = I2C2 on PA2/PA3 (LA-proven AF hunt 2026-11-10; HAL knows
     * I2C2 only at AF5/11/12/14 — the datasheet PDF column parse misled
     * to AF10, which is dead on these pins) */
    GPIOA->AFR[0] |= (11u << (2 * 4)) | (11u << (3 * 4));

    I2C2->CR1 = I2C_CR1_SWRST;
    I2C2->CR1 = 0;
    I2C2->CR2 = 24u;
    /* 400 kHz fast mode — the camera module carries its own external
     * pulls on this segment (owner 2026-11-10). SCL = PCLK/(3*CCR). */
    I2C2->CCR = 30u;               /* 400k in STANDARD mode: the clone FM bit makes SCL erratic (LA-proven 2026-11-11) */
    I2C2->TRISE = 25u;
    I2C2->CR1 = I2C_CR1_PE;      /* master-only: no ACK bit! (slave ACK
                                   * + OAR1=0 + comparator defect = our own
                                   * slave phantom-ACKs the local segment) */
    (void)I2C2->CR1;
}

#define I2C2_SPIN 24000u               /* ~1 ms hard cap @ 24 MHz */

static int i2c2_ev(uint32_t flag)
{
    for (uint32_t n = 0; n < I2C2_SPIN; n++)
        if (I2C2->SR1 & flag)
            return 1;
    return 0;
}

/* Stuck-bus rescue (never-die, fw 0.48): a slave holding SDA low (sensor
 * mid-reset, aborted read) survives ANY peripheral reset — SWRST alone
 * leaves the wire wedged and every later fwd fails forever. Bit-bang 9
 * SCL clocks until SDA releases, then a legal STOP, then hand the pins
 * back to the peripheral. ~100 kHz recovery clock, bounded everywhere. */
static void i2c2_bus_recover(void)
{
    GPIOA->MODER &= ~((3u << (2 * 2)) | (3u << (3 * 2)));
    GPIOA->MODER |= (1u << (2 * 2)) | (1u << (3 * 2));   /* GPIO output */
    GPIOA->OTYPER |= (1u << 2) | (1u << 3);              /* open-drain */
    GPIOA->BSRR = (1u << 2) | (1u << 3);                 /* release both */
    for (int i = 0; i < 9; i++) {
        GPIOA->BRR = (1u << 3);                          /* SCL low */
        for (volatile uint32_t d = 0; d < 60; d++) ;
        GPIOA->BSRR = (1u << 3);                         /* SCL high */
        for (volatile uint32_t d = 0; d < 60; d++) ;
        if (GPIOA->IDR & (1u << 2))
            break;                                       /* SDA released */
    }
    GPIOA->BRR = (1u << 2);                              /* STOP: SDA low */
    for (volatile uint32_t d = 0; d < 60; d++) ;
    GPIOA->BSRR = (1u << 3);                             /* SCL high */
    for (volatile uint32_t d = 0; d < 60; d++) ;
    GPIOA->BSRR = (1u << 2);                             /* SDA rises = STOP */
    for (volatile uint32_t d = 0; d < 60; d++) ;
    GPIOA->MODER &= ~((3u << (2 * 2)) | (3u << (3 * 2)));
    GPIOA->MODER |= (2u << (2 * 2)) | (2u << (3 * 2));   /* back to AF */
    GPIOA->AFR[0] &= ~((0xfu << (2 * 4)) | (0xfu << (3 * 4)));
    GPIOA->AFR[0] |= (11u << (2 * 4)) | (11u << (3 * 4));
    g_bus_recov++;
}

/* combined: [write n bytes] STOP [read m bytes] to g_fwd_tgt.
 * fw 0.4A (stress-found 2026-11-17): the clone I2C2 master cannot generate a
 * clean repeated-START after a write phase. With n>0 the last write byte is
 * still in the shift register when START fires (BTF is premature on this IP);
 * STOP completes the byte but START aborts it, so the downstream slave never
 * sees the word-address, never ACKs the read address, SDA floats to 0xff and
 * the comparator false-ACKs — the op "succeeds" with garbage. Bench-proven:
 * standalone write+STOP then read+START returns correct EEPROM data every
 * time; combined repeated-START returns 0xff. (n=0 pure reads were always
 * fine — no write byte in flight to abort.) So execute the kernel's combined
 * op as TWO bus transactions with a full STOP between: transparent to the
 * kernel (still [stat,reslen,data]), and every downstream device here (AT24
 * EEPROM, sc1220) supports current-address read after a dummy write. */
static int fwd_exec(uint8_t n, const uint8_t *w, uint8_t m, uint8_t *rout)
{
    if (I2C2->SR2 & I2C_SR2_BUSY) {    /* stale from a previous abort */
        I2C2->CR1 |= I2C_CR1_STOP;
        for (uint32_t k = 0; k < I2C2_SPIN && (I2C2->SR2 & I2C_SR2_BUSY); k++)
            ;
    }

    if (n) {                            /* write phase */
        I2C2->CR1 |= I2C_CR1_START;
        if (!i2c2_ev(I2C_SR1_SB))
            goto fail;
        I2C2->DR = g_fwd_tgt << 1;
        if (!i2c2_ev(I2C_SR1_ADDR))
            goto fail;
        (void)I2C2->SR2;
        for (uint8_t i = 0; i < n; i++) {
            if (!i2c2_ev(I2C_SR1_TXE))
                goto fail;
            I2C2->DR = w[i];
        }
        if (!i2c2_ev(I2C_SR1_BTF))
            goto fail;
        I2C2->CR1 |= I2C_CR1_STOP;      /* full STOP: clone finishes the byte */
        for (uint32_t k = 0; k < I2C2_SPIN && (I2C2->SR2 & I2C_SR2_BUSY); k++)
            ;
    }

    if (m) {                            /* read phase: fresh START */
        I2C2->CR1 |= I2C_CR1_START;
        if (!i2c2_ev(I2C_SR1_SB))
            goto fail;
        I2C2->DR = (g_fwd_tgt << 1) | 1u;
        if (!i2c2_ev(I2C_SR1_ADDR))
            goto fail;
        /* MULTI-BYTE READ FIX (fw 0.49): master receiver MUST ACK bytes
         * 0..m-2 or the slave releases SDA after byte 0. ACK set for the
         * receive phase ONLY, cleared before the last byte, never at
         * idle/address time (slave phantom-ACK trap). */
        if (m > 1)
            I2C2->CR1 |= I2C_CR1_ACK;
        (void)I2C2->SR2;
        for (uint8_t i = 0; i < m; i++) {
            if (i + 1 == m)
                I2C2->CR1 &= ~I2C_CR1_ACK;   /* NACK the last byte */
            if (!i2c2_ev(I2C_SR1_RXNE))
                goto fail;
            rout[i] = (uint8_t)I2C2->DR;
        }
        I2C2->CR1 |= I2C_CR1_STOP;   /* master-only: NEVER set ACK here
                                      * (the clone slave would phantom-ACK the
                                      * whole local bus — scan alternation bug
                                      * 2026-11-11) */
    }
    return 1;
fail:
    /* A failed transaction (address NACK on an empty address, timeout)
     * leaves this v1-clone master unreliable — the LA shows the local
     * bus wedged after the missing ACK (owner 2026-11-11: probe of 0x08
     * and the bus never recovers). Full peripheral reset instead of
     * hoping STOP+flag-clear is enough. If the WIRE is held (SDA/SCL
     * low — slave stuck mid-byte), SWRST alone cannot free it: bit-bang
     * the 9-clock rescue first (fw 0.48). Clean NACKs with an idle wire
     * skip straight to SWRST — no needless pin toggling. */
    if (!(GPIOA->IDR & ((1u << 2) | (1u << 3))))
        i2c2_bus_recover();
    I2C2->CR1 = I2C_CR1_SWRST;
    I2C2->CR1 = 0;
    I2C2->CR2 = 24u;
    I2C2->CCR = 30u;               /* 400k in STANDARD mode: the clone FM bit makes SCL erratic (LA-proven 2026-11-11) */
    I2C2->TRISE = 25u;
    I2C2->CR1 = I2C_CR1_PE;
    (void)I2C2->CR1;
    return 0;
}

/* ---- main: mailbox executor ---------------------------------------- */

static uint8_t fwd_local_w[FWD_MAX];
static uint8_t fwd_local_r[FWD_MAX];

static void batch_pump(void);

static void fwd_pump(void)
{
    if (g_fwd_go == 2) {
        g_fwd_go = 0;
        batch_pump();
        return;
    }
    if (!g_fwd_go)
        return;
    g_fwd_go = 0;
    g_fwd_stat = 0x01;                    /* BUSY */

    uint8_t n = g_fwd_wfill;
    for (uint8_t i = 0; i < n; i++)
        fwd_local_w[i] = g_fwd_wbuf[i];
    uint8_t m = g_fwd_rcnt;

    int ok = fwd_exec(n, fwd_local_w, m, fwd_local_r);
    if (ok) {
        for (uint8_t i = 0; i < m; i++)
            g_fwd_rbuf[i] = fwd_local_r[i];
        g_fwd_reslen = m;
        g_fwd_stat = 0x02;                /* DONE */
        g_fwd_ok++;
    } else {
        g_fwd_reslen = 0;
        g_fwd_stat = 0x04;                /* ERR */
        g_fwd_err++;
    }
    g_fwd_rpos = 0;
}

/* replay the collected [reg_hi reg_lo val] triplets to g_fwd_tgt */
static void batch_pump(void)
{
    uint16_t n = g_batch_len / 3u;
    uint8_t w[3];
    uint16_t ok = 0;

    for (uint16_t i = 0; i < n; i++) {
        if ((i & 63u) == 0)
            iwdg_feed();                  /* long replay: feed as we progress
                                          * (525 regs worst-case ~1 s of
                                          * bounded failures < 2 s IWDG) */
        w[0] = g_batch_buf[i * 3u];
        w[1] = g_batch_buf[i * 3u + 1u];
        w[2] = g_batch_buf[i * 3u + 2u];
        if (!fwd_exec(3, w, 0, (uint8_t *)0))   /* 0 = FAIL: stop the replay */
            break;
        ok++;
    }
    g_batch_played = ok;
    if (ok == n) {
        g_fwd_stat = 0x02;                /* DONE */
        g_fwd_ok++;
    } else {
        g_fwd_stat = 0x04;                /* ERR */
        g_fwd_err++;
    }
}

/* ---- boot housekeeping --------------------------------------------- */

/* Healthy point: CONFIRM_S seconds of uptime turn a trial image into a
 * confirmed one (the host may confirm earlier with 0x0A = 0x01). The run
 * time in the RAM block is what the bootloader reads after a watchdog
 * reset to tell a hang loop from a one-off. */
static void boot_service(void)
{
    uint32_t s = g_ms / 1000u;
    struct py32_meta m;
    uint8_t cmd;

    if (s != g_last_s) {
        g_last_s = s;
        g_br->run_s = s;
        if (!g_confirmed && s >= PY32_CONFIRM_S) {
            g_confirmed = 1;
            if (g_meta.state == PY32_STATE_TRIAL) {
                m = g_meta;
                m.state = PY32_STATE_NORMAL;
                m.strikes = 0;
                if (meta_store(&m) == 0)
                    g_meta = m;
                g_br->state = g_meta.state;
                g_br->strikes = g_meta.strikes;
            }
        }
    }

    if (!g_req)
        return;
    if (slave_idle_ms() < 2u)             /* let the command's transaction finish */
        return;
    cmd = g_req;
    g_req = 0;
    m = g_meta;
    if (cmd == PY32_CMD_STAY_BOOT) {
        m.request = PY32_REQ_STAY;        /* survives the reset in flash */
    } else if (cmd == PY32_CMD_ROLLBACK) {
        m.request = PY32_REQ_ROLLBACK;
    } else if (cmd == PY32_CMD_CONFIRM) {
        g_confirmed = 1;
        if (m.state == PY32_STATE_TRIAL) {
            m.state = PY32_STATE_NORMAL;
            m.strikes = 0;
        }
    } else {
        return;
    }
    if ((m.state != g_meta.state || m.strikes != g_meta.strikes || m.request != g_meta.request) &&
        meta_store(&m) != 0)
        return;                           /* flash failed: nothing requested */
    g_meta = m;
    g_br->state = g_meta.state;
    g_br->strikes = g_meta.strikes;
    if (cmd != PY32_CMD_CONFIRM) {
        delay_ms(30);
        NVIC_SystemReset();
    }
}

/* A fault must RESET, not die (fw 0.48). The IWDG would catch it anyway;
 * this is just faster, and the marker lets the bootloader count it. */
void HardFault_Handler(void)
{
    g_br->fault = 1;
    NVIC_SystemReset();
}

int main(void)
{
    /* snapshot WHY we booted before anything clears it: the host reads 0xF8
     * or 0x09 after stress to prove no silent IWDG/HardFault resets happened */
    g_reset_cause = (uint8_t)((RCC->CSR >> 24) & 0x7fu);
    RCC->CSR |= RCC_CSR_RMVF;

    SystemInit();
    SCB->VTOR = APP_SLOT_BASE + PY32_HDR_SIZE;   /* before the first interrupt */
    clock_init();
    iwdg_init();
    if (flash_unlock() == 0)
        flash_timing_load();

    meta_load();
    if (g_br->magic == PY32_BOOTRAM_MAGIC &&
        (g_br->active ? PY32_SLOT_B_BASE : PY32_SLOT_A_BASE) == APP_SLOT_BASE) {
        g_active = g_br->active;                  /* the bootloader's picture */
        g_slot_valid[0] = g_br->slot_valid[0];
        g_slot_valid[1] = g_br->slot_valid[1];
    } else {                                      /* started by hand, no bootloader picture */
        g_active = (APP_SLOT_BASE == PY32_SLOT_B_BASE);
        g_slot_valid[g_active] = 1;
    }
    g_br->magic = PY32_BOOTRAM_MAGIC;
    g_br->app_started = 1;

#if defined(PY32_TEST_HANG_BOOT)
    for (;;) { }                          /* test image: dies before serving */
#endif

    slave_init();
    i2c2_master_init();

    for (;;) {
        iwdg_feed();                      /* main loop alive -> feed */
        fwd_pump();
        boot_service();
        slave_service();
#if defined(PY32_TEST_HANG_S)
        if (g_br->run_s >= PY32_TEST_HANG_S)
            for (;;) { }                  /* test image: stops feeding late */
#endif
        __WFI();
    }
}
