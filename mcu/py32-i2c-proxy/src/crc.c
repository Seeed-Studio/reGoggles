#include "crc.h"

/* the table is built on first use (1 KB of RAM, no 1 KB table in flash) */
static uint32_t crc32_tab[256];
static uint8_t crc32_ready;

static void crc32_init(void)
{
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++)
            c = (c & 1u) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        crc32_tab[i] = c;
    }
    crc32_ready = 1;
}

uint32_t crc32(const void *data, uint32_t len, uint32_t crc)
{
    const uint8_t *p = data;
    if (!crc32_ready)
        crc32_init();
    crc = ~crc;
    while (len--)
        crc = crc32_tab[(crc ^ *p++) & 0xFFu] ^ (crc >> 8);
    return ~crc;
}

uint16_t crc16(const void *data, uint32_t len)
{
    const uint8_t *p = data;
    uint16_t crc = 0xFFFFu;
    while (len--) {
        crc ^= (uint16_t)(*p++) << 8;
        for (int k = 0; k < 8; k++)
            crc = (crc & 0x8000u) ? (uint16_t)((crc << 1) ^ 0x1021u)
                                  : (uint16_t)(crc << 1);
    }
    return crc;
}
