#ifndef CRC_H
#define CRC_H

#include <stdint.h>

/* CRC-32, reflected poly 0xEDB88320, init 0xFFFFFFFF, final xor: images.
 * CRC-16/CCITT-FALSE, poly 0x1021, init 0xFFFF: the metadata record.
 * Same polynomials as the SAMD21 bridge and wq_ota.c. */
uint32_t crc32(const void *data, uint32_t len, uint32_t crc);
uint16_t crc16(const void *data, uint32_t len);

#endif
