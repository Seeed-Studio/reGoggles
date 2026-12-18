#include "py32f0xx.h"
#include "flash.h"
#include "py32_proto.h"

#define SR_FLAGS    (FLASH_SR_EOP | FLASH_SR_WRPERR | FLASH_SR_USRLOCK | FLASH_SR_OPTVERR)
#define TIMING_TAB  0x1FFF0F6Cu     /* factory timing entry 4 = HSI 24 MHz */

int flash_unlock(void)
{
    FLASH->KEYR = FLASH_KEY1;
    FLASH->KEYR = FLASH_KEY2;
    return (FLASH->CR & FLASH_CR_LOCK) ? -1 : 0;
}

void flash_timing_load(void)
{
    const volatile uint32_t *tab = (const volatile uint32_t *)TIMING_TAB;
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

/* Nothing below the slots is ever erased or written: the bootloader protects
 * itself in software (option-byte write protection is a production decision). */
static int writable(uint32_t addr, uint32_t len)
{
    if (addr >= PY32_SLOT_A_BASE && addr + len <= PY32_SLOT_B_BASE + PY32_SLOT_SIZE)
        return 1;
    if ((addr == PY32_META0_ADDR || addr == PY32_META1_ADDR) && len == PY32_PAGE_SIZE)
        return 1;
    return 0;
}

static int op_wait(uint32_t crbits)
{
    uint32_t sr;
    while (FLASH->SR & FLASH_SR_BSY)
        ;
    sr = FLASH->SR;
    FLASH->SR |= SR_FLAGS;              /* write-1-to-clear */
    FLASH->CR &= ~crbits;
    return (sr & FLASH_SR_EOP) ? 0 : -2;
}

static void op_begin(void)
{
    FLASH->SR |= SR_FLAGS;
    while (FLASH->SR & FLASH_SR_BSY)
        ;
}

int flash_page_erase(uint32_t addr)
{
    if ((addr & (PY32_PAGE_SIZE - 1u)) || !writable(addr, PY32_PAGE_SIZE))
        return -1;
    op_begin();
    FLASH->CR |= FLASH_CR_PER | FLASH_CR_EOPIE;
    *(volatile uint32_t *)addr = 0xFFu;    /* the store names the page */
    __DMB();
    return op_wait(FLASH_CR_PER | FLASH_CR_EOPIE);
}

int flash_sector_erase(uint32_t addr)
{
    if ((addr & (PY32_SECTOR_SIZE - 1u)) || !writable(addr, PY32_SECTOR_SIZE))
        return -1;
    op_begin();
    FLASH->CR |= FLASH_CR_SER | FLASH_CR_EOPIE;
    *(volatile uint32_t *)addr = 0xFFu;
    __DMB();
    return op_wait(FLASH_CR_SER | FLASH_CR_EOPIE);
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

int flash_page_program(uint32_t addr, const uint8_t *page)
{
    if ((addr & (PY32_PAGE_SIZE - 1u)) || !writable(addr, PY32_PAGE_SIZE))
        return -1;
    op_begin();
    FLASH->CR |= FLASH_CR_PG | FLASH_CR_EOPIE;
    for (unsigned i = 0; i < PY32_PAGE_SIZE / 4u - 1u; i++)
        *(volatile uint32_t *)(addr + i * 4u) = rd32(page + i * 4u);
    FLASH->CR |= FLASH_CR_PGSTRT;           /* Puya's order: arm before the last word */
    *(volatile uint32_t *)(addr + PY32_PAGE_SIZE - 4u) = rd32(page + PY32_PAGE_SIZE - 4u);
    __DMB();
    int rc = op_wait(FLASH_CR_PG | FLASH_CR_EOPIE);
    if (rc)
        return rc;
    for (unsigned i = 0; i < PY32_PAGE_SIZE; i++)
        if (*(volatile uint8_t *)(addr + i) != page[i])
            return -2;
    return 0;
}
