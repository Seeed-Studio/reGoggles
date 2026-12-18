#ifndef SYS_H
#define SYS_H

#include <stdint.h>

extern volatile uint32_t g_ms;       /* SysTick, 1 kHz */

void clock_init(void);               /* HSI 24 MHz, SysTick 1 kHz */
void iwdg_init(void);                /* ~2 s backstop; not started under a debugger */
void iwdg_feed(void);
void delay_ms(uint32_t ms);

#endif
