#ifndef FLASH_H
#define FLASH_H

#include <stdint.h>

/* Bare-register flash control for the PY32F031 (no HAL sources in tree).
 * Sequences mirror Puya's CMSIS algorithm. Every erase or program stalls the
 * WHOLE core for its duration (measured 2026-12-09: page program 1.1 ms,
 * page and sector erase 3.9 ms) — even code running from RAM — so the I2C
 * slave cannot answer while one runs; callers keep them short and the host
 * stays off the bus for PY32_T_FLASH_MS afterwards. */
int flash_unlock(void);
void flash_timing_load(void);        /* Puya's HSI 24 MHz timing words */
int flash_page_erase(uint32_t addr);             /* one 128 B page */
int flash_sector_erase(uint32_t addr);           /* one 4 KB sector */
int flash_page_program(uint32_t addr, const uint8_t *page);   /* 128 B, read back */

#endif
