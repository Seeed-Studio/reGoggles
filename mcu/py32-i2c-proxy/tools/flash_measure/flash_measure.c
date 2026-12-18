/*
 * flash_measure — one-off on-chip flash measurements for the bootloader design
 * (PY32F031K28U7, HSI 24 MHz). Built and flashed over SWD only; never shipped.
 *
 * Results land in g_res (read over SWD). Only the last page of sector 13 and
 * sectors 14 / 15 are touched, and they are left blank again.
 */
#include "py32f0xx.h"
#include <stdint.h>
#include <stddef.h>

#define PAGE         128u
#define P13          0x0800DF00u     /* last page of sector 13 */
#define S14          0x0800E000u     /* sector 14 */
#define S15          0x0800F000u     /* sector 15 */
#define TIMING_TAB   0x1FFF0F6Cu     /* factory timing entry 4 = HSI 24 MHz */

#define SR_FLAGS     (FLASH_SR_EOP | FLASH_SR_WRPERR | FLASH_SR_USRLOCK | FLASH_SR_OPTVERR)

struct res {
    uint32_t magic;
    uint32_t timing[5];
    uint32_t optr, sdkr, wrpr, acr;
    uint32_t t_prog_us[4];
    uint32_t t_perase_us;
    uint32_t t_serase_us;
    uint32_t sr_prog, sr_perase, sr_serase;
    uint32_t prog_ok;
    uint32_t perase_scope_ok;
    uint32_t serase_scope_ok;
    uint32_t ram_exec_ok;
    uint32_t loop_base_ram_us, loop_base_flash_us;
    uint32_t stall_ram_us[3];         /* during: page program, page erase, sector erase */
    uint32_t stall_flash_us[3];
    uint32_t hardfaults;
    uint32_t blank_ok;
    uint32_t done;
};

static volatile struct res g_res;
static volatile uint32_t g_cnt = 1u;
static volatile uint32_t g_sum;
static volatile uint32_t g_sink;
static uint8_t ram_copy[128] __attribute__((aligned(4)));

static void clock_init(void)
{
    RCC->ICSCR = (RCC->ICSCR & ~RCC_ICSCR_HSI_FS_Msk) |
                 (4u << RCC_ICSCR_HSI_FS_Pos);
    SystemCoreClock = 24000000u;
}

/* free-running 24-bit counter at 24 MHz, no interrupt */
static void systick_free(void)
{
    SysTick->CTRL = 0;
    SysTick->LOAD = 0xFFFFFFu;
    SysTick->VAL = 0;
    SysTick->CTRL = SysTick_CTRL_CLKSOURCE_Msk | SysTick_CTRL_ENABLE_Msk;
}

#define US(t)      ((t) / 24u)

static void flash_unlock(void)
{
    FLASH->KEYR = FLASH_KEY1;
    FLASH->KEYR = FLASH_KEY2;
}

/* the values Puya's algorithm loads for HSI 24 MHz */
static void flash_timing(void)
{
    const volatile uint32_t *tab = (const volatile uint32_t *)TIMING_TAB;
    for (unsigned i = 0; i < 5; i++)
        g_res.timing[i] = tab[i];
    FLASH->TS0 = tab[0] & 0xFFu;
    FLASH->TS3 = (tab[0] >> 8) & 0xFFu;
    FLASH->TS1 = (tab[0] >> 16) & 0x1FFu;
    FLASH->TS2P = tab[1] & 0xFFu;
    FLASH->TPS3 = (tab[1] >> 16) & 0x7FFu;
    FLASH->PERTPE = tab[2] & 0x1FFFFu;
    FLASH->SMERTPE = tab[3] & 0x1FFFFu;
    FLASH->PRGTPE = tab[4] & 0xFFFFu;
    FLASH->PRETPE = (tab[4] >> 16) & 0xFFFFu;
}

static void flags_clear(void)
{
    FLASH->SR |= SR_FLAGS;              /* write-1-to-clear */
}

static int op_wait(uint32_t crbits, volatile uint32_t *sr_out)
{
    uint32_t sr;
    while (FLASH->SR & FLASH_SR_BSY)
        ;
    sr = FLASH->SR;
    flags_clear();
    FLASH->CR &= ~crbits;
    if (sr_out)
        *sr_out = sr;
    return (sr & FLASH_SR_EOP) ? 1 : 0;
}

/* load words 0..30 and arm PGSTRT; the caller's store to *last starts it
 * (same order as Puya's algorithm) */
static void page_arm(uint32_t addr, uint32_t seed, volatile uint32_t **last, uint32_t *lastval)
{
    flags_clear();
    while (FLASH->SR & FLASH_SR_BSY)
        ;
    FLASH->CR |= FLASH_CR_PG | FLASH_CR_EOPIE;
    for (unsigned i = 0; i < PAGE / 4u - 1u; i++)
        *(volatile uint32_t *)(addr + i * 4u) = seed + i;
    FLASH->CR |= FLASH_CR_PGSTRT;
    *last = (volatile uint32_t *)(addr + PAGE - 4u);
    *lastval = seed + PAGE / 4u - 1u;
}

static uint32_t page_prog(uint32_t addr, uint32_t seed, int *ok, volatile uint32_t *sr_out)
{
    volatile uint32_t *last;
    uint32_t lastval, t0, t1;
    page_arm(addr, seed, &last, &lastval);
    t0 = SysTick->VAL;
    *last = lastval;
    __DMB();
    *ok = op_wait(FLASH_CR_PG | FLASH_CR_EOPIE, sr_out);
    t1 = SysTick->VAL;
    return (t0 - t1) & 0xFFFFFFu;
}

static int blank(uint32_t addr, uint32_t len)
{
    for (uint32_t i = 0; i < len; i++)
        if (*(volatile uint8_t *)(addr + i) != 0xFFu)
            return 0;
    return 1;
}

static int pattern_ok(uint32_t addr, uint32_t seed)
{
    for (unsigned i = 0; i < PAGE / 4u; i++)
        if (*(volatile uint32_t *)(addr + i * 4u) != seed + i)
            return 0;
    return 1;
}

static uint32_t page_erase(uint32_t addr, int *ok, volatile uint32_t *sr_out)
{
    uint32_t t0, t1;
    flags_clear();
    while (FLASH->SR & FLASH_SR_BSY)
        ;
    FLASH->CR |= FLASH_CR_PER | FLASH_CR_EOPIE;
    t0 = SysTick->VAL;
    *(volatile uint32_t *)addr = 0xFFu;
    __DMB();
    *ok = op_wait(FLASH_CR_PER | FLASH_CR_EOPIE, sr_out);
    t1 = SysTick->VAL;
    return (t0 - t1) & 0xFFFFFFu;
}

static uint32_t sector_erase(uint32_t addr, int *ok, volatile uint32_t *sr_out)
{
    uint32_t t0, t1;
    flags_clear();
    while (FLASH->SR & FLASH_SR_BSY)
        ;
    FLASH->CR |= FLASH_CR_SER | FLASH_CR_EOPIE;
    t0 = SysTick->VAL;
    *(volatile uint32_t *)addr = 0xFFu;
    __DMB();
    *ok = op_wait(FLASH_CR_SER | FLASH_CR_EOPIE, sr_out);
    t1 = SysTick->VAL;
    return (t0 - t1) & 0xFFFFFFu;
}

static void erase_arm(uint32_t crbits)
{
    flags_clear();
    while (FLASH->SR & FLASH_SR_BSY)
        ;
    FLASH->CR |= crbits | FLASH_CR_EOPIE;
}

/* Identical bodies: one copy is executed from RAM, one from flash. The store
 * to *reg starts the flash op under test (or is a no-op into RAM). */
#define STALL_BODY \
{ \
    uint32_t t0, t1, s = 0; \
    t0 = SysTick->VAL; \
    *reg = val; \
    while (n--) \
        s += g_cnt; \
    t1 = SysTick->VAL; \
    g_sum += s; \
    return (t0 - t1) & 0xFFFFFFu; \
}

__attribute__((noinline, used, section(".text.ramcode")))
static uint32_t stall_ram_src(volatile uint32_t *reg, uint32_t val, uint32_t n) STALL_BODY
__attribute__((noinline, used, section(".text.ramcode")))
static void stall_ram_end(void) { }
__attribute__((noinline, used))
static uint32_t stall_flash(volatile uint32_t *reg, uint32_t val, uint32_t n) STALL_BODY

typedef uint32_t (*stall_fn_t)(volatile uint32_t *, uint32_t, uint32_t);

void HardFault_Handler(void)
{
    g_res.hardfaults++;
    if (g_res.hardfaults > 100000u)
        for (;;)
            ;
}

int main(void)
{
    int ok;
    uint32_t t;
    stall_fn_t ram_fn;

    g_res.magic = 0x53504B31u;             /* "SPK1" */
    SystemInit();
    clock_init();
    systick_free();

    g_res.optr = FLASH->OPTR;
    g_res.sdkr = FLASH->SDKR;
    g_res.wrpr = FLASH->WRPR;
    g_res.acr = FLASH->ACR;
    flash_unlock();
    flash_timing();

    /* 1. page programs: 0x0800F000, 0x0800F080 (sector 15), 0x0800DF00 (sector 13), 0x0800E000 (sector 14) */
    {
        const uint32_t a[4] = { S15, S15 + PAGE, P13, S14 };
        for (unsigned i = 0; i < 4; i++) {
            uint32_t seed = 0x11110000u + i * 0x100u;
            t = page_prog(a[i], seed, &ok, i == 0 ? &g_res.sr_prog : NULL);
            g_res.t_prog_us[i] = US(t);
            g_res.prog_ok = (g_res.prog_ok << 1) | (unsigned)(ok && pattern_ok(a[i], seed));
        }
    }

    /* 2. page erase one page of sector 15: its neighbour must survive */
    t = page_erase(S15, &ok, &g_res.sr_perase);
    g_res.t_perase_us = US(t);
    g_res.perase_scope_ok = (unsigned)(ok && blank(S15, PAGE) &&
                                      pattern_ok(S15 + PAGE, 0x11110100u));

    /* 3. sector erase 14: its sector and nothing else */
    t = sector_erase(S14, &ok, &g_res.sr_serase);
    g_res.t_serase_us = US(t);
    g_res.serase_scope_ok = (unsigned)(ok && blank(S14, 4096u) &&
                                       pattern_ok(S15 + PAGE, 0x11110100u) &&
                                       pattern_ok(P13, 0x11110200u));

    /* 4. does code run from RAM? */
    {
        uint32_t src = (uint32_t)(uintptr_t)&stall_ram_src & ~1u;
        uint32_t end = (uint32_t)(uintptr_t)&stall_ram_end & ~1u;
        uint32_t len = end - src;
        for (uint32_t i = 0; i < len; i++)
            ram_copy[i] = *(const uint8_t *)(src + i);
        ram_fn = (stall_fn_t)((uint32_t)(uintptr_t)ram_copy | 1u);
        t = ram_fn(&g_sink, 0, 2000u);
        g_res.ram_exec_ok = (unsigned)(t != 0 && t < 2000u * 400u);
    }

    /* 5. stall: loop time when the loop's own store starts a real flash op */
    {
        const uint32_t n = 2000u;
        volatile uint32_t *last;
        uint32_t lastval;

        g_res.loop_base_ram_us = US(ram_fn(&g_sink, 0, n));
        g_res.loop_base_flash_us = US(stall_flash(&g_sink, 0, n));

        /* a) page program at 0x0800E000 */
        page_arm(S14, 0x22220000u, &last, &lastval);
        t = ram_fn(last, lastval, n);
        g_res.stall_ram_us[0] = US(t) - g_res.loop_base_ram_us;
        op_wait(FLASH_CR_PG | FLASH_CR_EOPIE, NULL);

        page_arm(S14, 0x33330000u, &last, &lastval);
        t = stall_flash(last, lastval, n);
        g_res.stall_flash_us[0] = US(t) - g_res.loop_base_flash_us;
        op_wait(FLASH_CR_PG | FLASH_CR_EOPIE, NULL);

        /* b) page erase of 0x0800E000 */
        erase_arm(FLASH_CR_PER);
        t = ram_fn((volatile uint32_t *)S14, 0xFFu, n);
        g_res.stall_ram_us[1] = US(t) - g_res.loop_base_ram_us;
        op_wait(FLASH_CR_PER | FLASH_CR_EOPIE, NULL);

        page_prog(S14, 0x44440000u, &ok, NULL);
        erase_arm(FLASH_CR_PER);
        t = stall_flash((volatile uint32_t *)S14, 0xFFu, n);
        g_res.stall_flash_us[1] = US(t) - g_res.loop_base_flash_us;
        op_wait(FLASH_CR_PER | FLASH_CR_EOPIE, NULL);

        /* c) sector erase of 14 */
        page_prog(S14, 0x55550000u, &ok, NULL);
        page_prog(S14 + PAGE, 0x66660000u, &ok, NULL);
        erase_arm(FLASH_CR_SER);
        t = ram_fn((volatile uint32_t *)S14, 0xFFu, n);
        g_res.stall_ram_us[2] = US(t) - g_res.loop_base_ram_us;
        op_wait(FLASH_CR_SER | FLASH_CR_EOPIE, NULL);

        page_prog(S14, 0x77770000u, &ok, NULL);
        erase_arm(FLASH_CR_SER);
        t = stall_flash((volatile uint32_t *)S14, 0xFFu, n);
        g_res.stall_flash_us[2] = US(t) - g_res.loop_base_flash_us;
        op_wait(FLASH_CR_SER | FLASH_CR_EOPIE, NULL);
    }

    /* 6. cleanup: everything back to blank */
    page_erase(S15 + PAGE, &ok, NULL);
    page_erase(P13, &ok, NULL);
    sector_erase(S14, &ok, NULL);
    FLASH->CR |= FLASH_CR_LOCK;
    g_res.blank_ok = (unsigned)(blank(S14, 8192u) && blank(P13, PAGE));
    g_res.done = 0xD0E0D015u;
    for (;;)
        ;
}
