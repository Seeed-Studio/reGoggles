#include "py32f0xx.h"
#include "sys.h"

volatile uint32_t g_ms;

void SysTick_Handler(void)
{
    g_ms++;
}

void clock_init(void)
{
    RCC->ICSCR = (RCC->ICSCR & ~RCC_ICSCR_HSI_FS_Msk) |
                 (4u << RCC_ICSCR_HSI_FS_Pos);         /* HSI_FS 4 = 24 MHz */
    SystemCoreClock = 24000000u;

    SysTick->LOAD = (SystemCoreClock / 1000u) - 1u;
    SysTick->VAL = 0u;
    SysTick->CTRL = SysTick_CTRL_CLKSOURCE_Msk | SysTick_CTRL_ENABLE_Msk |
                    SysTick_CTRL_TICKINT_Msk;
    /* SysTick stays at reset priority 0 so it preempts I2C (set to 1). */
}

/* Any hang that starves the main loop (IRQ storm, deadlock, fault loop)
 * resets the chip in ~2 s; the bridge drops off TWI1 for milliseconds and
 * the kernel driver's retries ride it out.
 *
 * SWD-safe (bench 2026-11-17): no DBGMCU writes on this clone — a blind RMW
 * into the debug block is the prime suspect for the SWD DP wedging after
 * boot. Instead the watchdog is not started when a debugger is attached
 * (DHCSR.C_DEBUGEN): a connect-under-reset flash then never trips it. */
void iwdg_init(void)
{
    if (*(volatile uint32_t *)0xE000EDF0u & 1u)       /* DHCSR.C_DEBUGEN */
        return;
    IWDG->KR = 0x5555u;                  /* unlock PR/RLR */
    IWDG->PR = 4u;                       /* /64: 32768/64 = 512 Hz */
    IWDG->RLR = 1024u;                   /* ~2 s timeout */
    for (uint32_t n = 0; n < 24000u && IWDG->SR; n++)
        ;                                /* bounded wait for PVU/RVU clear */
    IWDG->KR = 0xAAAAu;                  /* reload */
    IWDG->KR = 0xCCCCu;                  /* start (LSI auto-enabled) */
}

void iwdg_feed(void)
{
    IWDG->KR = 0xAAAAu;
}

void delay_ms(uint32_t ms)
{
    uint32_t t0 = g_ms;
    while ((uint32_t)(g_ms - t0) < ms)
        iwdg_feed();
}
