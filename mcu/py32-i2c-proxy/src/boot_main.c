/*
 * boot_main.c — PY32 bridge bootloader (0x08000000, 8 KB, never updated in
 * the field).
 *
 * Reset -> here. Checks both slot images (header + CRC), serves the
 * application's requests, accounts for boots that never reached the healthy
 * point, then jumps to the active slot — or serves the I2C upgrade at 0x11
 * until the host is done or 30 s pass. With no valid image it stays in that
 * mode forever: the module can always be re-flashed over I2C.
 */
#include <stddef.h>
#include "py32f0xx.h"
#include "py32_proto.h"
#include "sys.h"
#include "i2c_slave.h"
#include "flash.h"
#include "boot_meta.h"
#include "crc.h"

#define CAUSE_PIN  0x04u
#define CAUSE_PWR  0x08u
#define CAUSE_SFT  0x10u
#define CAUSE_IWDG 0x20u
#define CAUSE_WWDG 0x40u

static volatile uint8_t ota_req;          /* command from the ISR, run by the main loop */
static volatile uint8_t ota_state = PY32_OTA_IDLE;
static volatile uint8_t ota_error;
static volatile uint32_t ota_offset, ota_size, ota_crc_expect;
static volatile uint8_t ota_buflen;
static volatile uint32_t ota_last_ms;     /* last write to the upgrade block */
static uint8_t ota_target;                /* slot being written */
static uint32_t erase_next;
static uint8_t ota_buf[PY32_PAGE_SIZE] __attribute__((aligned(4)));
static uint8_t stay_in_boot;

static uint32_t slot_base(int slot)
{
    return slot ? PY32_SLOT_B_BASE : PY32_SLOT_A_BASE;
}

/* ---- register model (bootloader) ------------------------------------ */

uint8_t slave_reg_read8(uint8_t r)
{
    uint8_t v;
    if (sys_reg_read8(r, 1, &v))
        return v;
    switch (r) {
    case PY32_REG_OTA_STATE:
        return ota_state;
    case PY32_REG_OTA_ERROR:
        return ota_error;
    case PY32_REG_OTA_OFFSET:
    case PY32_REG_OTA_OFFSET + 1u:
    case PY32_REG_OTA_OFFSET + 2u:
    case PY32_REG_OTA_OFFSET + 3u:
        return (uint8_t)(ota_offset >> (8u * (r - PY32_REG_OTA_OFFSET)));
    case PY32_REG_OTA_BUFLEN:
        return ota_buflen;
    case PY32_REG_OTA_TFLASH:
        return PY32_T_FLASH_MS;
    case PY32_REG_OTA_TERASE:
        return PY32_T_ERASE_MS;
    default:
        return 0xFF;
    }
}

void slave_reg_write8(uint8_t r, uint8_t v)
{
    unsigned sh;
    if (r >= PY32_REG_OTA_STATE)
        ota_last_ms = g_ms;
    switch (r) {
    case PY32_REG_OTA_SIZE:
    case PY32_REG_OTA_SIZE + 1u:
    case PY32_REG_OTA_SIZE + 2u:
    case PY32_REG_OTA_SIZE + 3u:
        sh = 8u * (r - PY32_REG_OTA_SIZE);
        if (sh == 0)
            ota_size = v;                 /* the first byte restarts the field */
        else
            ota_size |= (uint32_t)v << sh;
        break;
    case PY32_REG_OTA_CRC:
    case PY32_REG_OTA_CRC + 1u:
    case PY32_REG_OTA_CRC + 2u:
    case PY32_REG_OTA_CRC + 3u:
        sh = 8u * (r - PY32_REG_OTA_CRC);
        if (sh == 0)
            ota_crc_expect = v;
        else
            ota_crc_expect |= (uint32_t)v << sh;
        break;
    case PY32_REG_OTA_DATA:
        if (ota_state == PY32_OTA_READY && ota_buflen < PY32_PAGE_SIZE)
            ota_buf[ota_buflen++] = v;
        break;
    case PY32_REG_OTA_CMD:
        ota_req = v;
        break;
    default:
        break;
    }
}

int slave_rx_park(uint8_t r)
{
    return r == PY32_REG_OTA_DATA;
}

uint8_t slave_tx_park(void)
{
    return 0;
}

void slave_on_read_start(void)
{
}

/* ---- upgrade service (main loop only; the ISR never touches flash) ---- */

static void ota_fail(uint8_t err)
{
    ota_error = err;
    ota_state = PY32_OTA_ERROR;
}

static void rd(void *dst, uint32_t addr, uint32_t len)
{
    uint8_t *d = dst;
    for (uint32_t i = 0; i < len; i++)
        d[i] = *(volatile uint8_t *)(addr + i);
}

static uint8_t ota_verify(void)
{
    uint32_t base = slot_base(ota_target);
    struct py32_img_hdr h;
    uint32_t sp, pc, crc;

    rd(&h, base, sizeof h);
    if (h.magic != PY32_IMG_MAGIC || h.layout != PY32_IMG_LAYOUT ||
        h.hdr_crc != crc32(&h, offsetof(struct py32_img_hdr, hdr_crc), 0u))
        return PY32_OTA_ERR_HEADER;
    if (h.link_base != base + PY32_HDR_SIZE)
        return PY32_OTA_ERR_WRONG_SLOT;
    if (h.length + PY32_HDR_SIZE != ota_size)
        return PY32_OTA_ERR_SIZE;
    sp = *(volatile uint32_t *)(base + PY32_HDR_SIZE);
    pc = *(volatile uint32_t *)(base + PY32_HDR_SIZE + 4u);
    if ((sp & 0xFFFE0000u) != 0x20000000u || sp < 0x20000100u || sp > 0x20002000u ||
        !(pc & 1u) || (pc - 1u) < base || (pc - 1u) >= base + PY32_SLOT_SIZE)
        return PY32_OTA_ERR_HEADER;
    crc = crc32((const void *)(base + PY32_HDR_SIZE), h.length, 0u);
    if (crc != h.crc32 || (ota_crc_expect && crc != ota_crc_expect))
        return PY32_OTA_ERR_CRC;
    return PY32_OTA_ERR_NONE;
}

static void ota_cmd(uint8_t cmd)
{
    struct py32_meta m;
    uint8_t err;

    ota_error = PY32_OTA_ERR_NONE;
    switch (cmd) {
    case PY32_OTA_CMD_BEGIN:
        if (ota_state != PY32_OTA_IDLE && ota_state != PY32_OTA_ERROR) {
            ota_error = PY32_OTA_ERR_STATE;
            return;
        }
        if (ota_size < PY32_HDR_SIZE + 64u || ota_size > PY32_SLOT_SIZE) {
            ota_fail(PY32_OTA_ERR_SIZE);
            return;
        }
        ota_target = g_active ^ 1u;
        erase_next = slot_base(ota_target);
        ota_offset = 0;
        ota_buflen = 0;
        ota_state = PY32_OTA_ERASING;
        break;

    case PY32_OTA_CMD_FLASH:
        if (ota_state != PY32_OTA_READY) {
            ota_error = PY32_OTA_ERR_STATE;
            return;
        }
        if (ota_buflen == 0) {
            ota_error = PY32_OTA_ERR_STATE;
            return;
        }
        if (ota_offset + PY32_PAGE_SIZE > ((ota_size + PY32_PAGE_SIZE - 1u) & ~(PY32_PAGE_SIZE - 1u)) ||
            ota_offset + PY32_PAGE_SIZE > PY32_SLOT_SIZE) {
            ota_error = PY32_OTA_ERR_SIZE;
            return;
        }
        __builtin_memset(ota_buf + ota_buflen, 0xFF, PY32_PAGE_SIZE - ota_buflen);
        iwdg_feed();
        if (flash_page_program(slot_base(ota_target) + ota_offset, ota_buf)) {
            ota_fail(PY32_OTA_ERR_FLASH);
            return;
        }
        ota_offset += PY32_PAGE_SIZE;
        ota_buflen = 0;
        break;

    case PY32_OTA_CMD_FINALIZE:
        if (ota_state != PY32_OTA_READY) {
            ota_error = PY32_OTA_ERR_STATE;
            return;
        }
        if (ota_offset != ((ota_size + PY32_PAGE_SIZE - 1u) & ~(PY32_PAGE_SIZE - 1u))) {
            ota_fail(PY32_OTA_ERR_INCOMPLETE);
            return;
        }
        ota_state = PY32_OTA_VERIFYING;
        err = ota_verify();
        if (err) {
            ota_fail(err);
            return;
        }
        g_slot_valid[ota_target] = (uint8_t)(image_check(slot_base(ota_target)) == 0);
        ota_state = PY32_OTA_DONE;
        break;

    case PY32_OTA_CMD_ABORT:
        ota_state = PY32_OTA_IDLE;
        ota_last_ms = g_ms;
        if (g_slot_valid[g_active]) {       /* the host gave up: back to work now */
            delay_ms(30);
            NVIC_SystemReset();
        }
        break;

    case PY32_OTA_CMD_ACTIVATE:
        if (ota_state != PY32_OTA_DONE) {
            ota_error = PY32_OTA_ERR_STATE;
            return;
        }
        m = g_meta;
        m.prev = g_active;
        m.active = ota_target;
        m.state = PY32_STATE_TRIAL;
        m.strikes = 0;
        m.request = PY32_REQ_NONE;
        if (meta_store(&m)) {
            ota_fail(PY32_OTA_ERR_FLASH);
            return;
        }
        delay_ms(30);                      /* let the host see the last byte land */
        NVIC_SystemReset();
        break;

    default:
        ota_error = PY32_OTA_ERR_STATE;
        break;
    }
}

static void ota_pump(void)
{
    if (ota_req) {
        if (slave_idle_ms() >= 1u) {       /* never while a transaction is live */
            uint8_t cmd = ota_req;
            ota_req = 0;
            ota_cmd(cmd);
        }
        return;
    }
    if (ota_state == PY32_OTA_ERASING) {
        /* one sector per pass: each erase stalls the core ~3.9 ms */
        if (flash_sector_erase(erase_next)) {
            ota_fail(PY32_OTA_ERR_FLASH);
            return;
        }
        erase_next += PY32_SECTOR_SIZE;
        if (erase_next >= slot_base(ota_target) + PY32_SLOT_SIZE) {
            ota_state = PY32_OTA_READY;
            g_slot_valid[ota_target] = 0;    /* erased: invalid until verified */
        }
        return;
    }
    if ((uint32_t)(g_ms - ota_last_ms) >= PY32_BOOT_IDLE_MS) {
        ota_state = PY32_OTA_IDLE;        /* an abandoned session is closed */
        ota_last_ms = g_ms;
        if (g_slot_valid[g_active])
            NVIC_SystemReset();           /* nobody needs the bootloader: back to work */
    }
}

/* ---- boot decision ---------------------------------------------------- */

static void jump_to_app(uint32_t base)
{
    uint32_t sp = *(volatile uint32_t *)(base + PY32_HDR_SIZE);
    uint32_t pc = *(volatile uint32_t *)(base + PY32_HDR_SIZE + 4u);

    if ((sp & 0xFFFE0000u) != 0x20000000u || sp < 0x20000100u || sp > 0x20002000u)
        return;
    if (!(pc & 1u) || (pc - 1u) < base + PY32_HDR_SIZE || (pc - 1u) >= base + PY32_SLOT_SIZE)
        return;
    g_br->run_s = 0;
    g_br->fault = 0;
    g_br->app_started = 0;
    SysTick->CTRL = 0;                     /* the application brings its own */
    NVIC_DisableIRQ(I2C1_IRQn);
    __disable_irq();
    SCB->VTOR = base + PY32_HDR_SIZE;
    __DSB();
    __ISB();
    __set_MSP(sp);
    __enable_irq();                        /* leaving PRIMASK set would kill the application */
    ((void (*)(void))pc)();
}

static void boot_account(void)
{
    struct py32_meta m = g_meta;
    uint8_t other = m.active ^ 1u;
    int changed = 0;
    int faulted = 0, ram_ok = 0, started = 0;
    uint8_t last_run = 0;

    if (g_br->magic == PY32_BOOTRAM_MAGIC) {
        ram_ok = 1;
        faulted = g_br->fault;
        started = g_br->app_started;
        last_run = g_br->run_s > 255u ? 255u : (uint8_t)g_br->run_s;
    } else {
        g_br->hang_runs = 0;               /* power-on: no history */
        g_br->wd_boots = 0;
    }
    g_br->magic = PY32_BOOTRAM_MAGIC;
    g_br->last_run_s = last_run;
    g_br->run_s = 0;                       /* the application counts from here */
    g_br->fault = 0;
    g_br->app_started = 0;

    if (m.request == PY32_REQ_STAY) {
        m.request = PY32_REQ_NONE;
        changed = 1;
        stay_in_boot = 1;
    } else if (m.request == PY32_REQ_ROLLBACK) {
        m.request = PY32_REQ_NONE;
        changed = 1;
        if (image_check(slot_base(other)) == 0) {
            m.prev = m.active;
            m.active = other;
            m.state = PY32_STATE_TRIAL;
            m.strikes = 0;
        }
    }

    if (!stay_in_boot) {
        if (g_reset_cause & (CAUSE_IWDG | CAUSE_WWDG)) {
            if (g_br->wd_boots != 0xFFFFu)
                g_br->wd_boots++;
            g_br->hang_runs = (uint8_t)((ram_ok && last_run < PY32_HANG_WINDOW_S) ? g_br->hang_runs + 1u : 0u);
        } else if ((g_reset_cause & CAUSE_SFT) && faulted) {
            g_br->hang_runs = (uint8_t)((ram_ok && last_run < PY32_HANG_WINDOW_S) ? g_br->hang_runs + 1u : 0u);
        } else if (g_reset_cause & (CAUSE_SFT | CAUSE_PWR | CAUSE_PIN)) {
            g_br->hang_runs = 0;          /* a clean reset is not a hang */
        }

        /* On trial, every boot that follows an unfinished trial run counts;
         * a power cycle (RAM lost) counts too. Three and the old slot wins. */
        if (m.state == PY32_STATE_TRIAL && (!ram_ok || started)) {
            m.strikes++;
            changed = 1;
        }
        if (m.strikes > PY32_STRIKE_LIMIT) {
            m.strikes = 0;
            changed = 1;
            if (image_check(slot_base(m.prev)) == 0) {
                uint8_t old = m.active;
                m.active = m.prev;
                m.prev = old;
                m.state = PY32_STATE_TRIAL;
            } else {
                m.state = PY32_STATE_NORMAL;   /* nothing to fall back to */
            }
        } else if (m.state != PY32_STATE_TRIAL && g_br->hang_runs >= 3u) {
            g_br->hang_runs = 0;
            if (image_check(slot_base(other)) == 0) {
                m.prev = m.active;
                m.active = other;
                m.state = PY32_STATE_TRIAL;
                m.strikes = 0;
                changed = 1;
            }
        }
    }

    g_meta = m;                            /* what this boot runs with */
    if (changed)
        meta_store(&m);
}

int main(void)
{
    g_reset_cause = (uint8_t)((RCC->CSR >> 24) & 0x7Fu);
    RCC->CSR |= RCC_CSR_RMVF;

    SystemInit();
    clock_init();
    iwdg_init();
    if (flash_unlock() == 0)
        flash_timing_load();

    meta_load();
    boot_account();
    g_active = g_meta.active;
    g_slot_valid[0] = (uint8_t)(image_check(PY32_SLOT_A_BASE) == 0);
    g_slot_valid[1] = (uint8_t)(image_check(PY32_SLOT_B_BASE) == 0);
    g_br->slot_valid[0] = g_slot_valid[0];
    g_br->slot_valid[1] = g_slot_valid[1];
    g_br->active = g_active;
    g_br->state = g_meta.state;
    g_br->strikes = g_meta.strikes;

    if (!stay_in_boot) {
        if (g_slot_valid[g_active]) {
            jump_to_app(slot_base(g_active));
        } else if (g_slot_valid[g_active ^ 1u]) {
            /* Fall back and SAY so: the record must name the slot that runs */
            struct py32_meta m = g_meta;
            uint8_t old = g_active;
            m.active = g_active ^ 1u;
            m.prev = old;
            m.state = PY32_STATE_TRIAL;
            m.strikes = 0;
            if (meta_store(&m) == 0)
                g_meta = m;
            g_active = g_meta.active;
            g_br->active = g_active;
            g_br->state = g_meta.state;
            g_br->strikes = g_meta.strikes;
            jump_to_app(slot_base(g_active));
        }
    }

    /* No bootable image, or the application asked to stay: serve the upgrade.
     * With a valid active image this ends by itself after PY32_BOOT_IDLE_MS
     * without traffic; without one it never does — the module stays
     * recoverable. */
    slave_init();
    ota_last_ms = g_ms;
    for (;;) {
        iwdg_feed();
        ota_pump();
        slave_service();
        __WFI();
    }
}
