#ifndef BOOT_META_H
#define BOOT_META_H

#include <stdint.h>
#include "py32_proto.h"

/* State both images share: the metadata record (flash, the newer valid page
 * wins) and the RAM block the bootloader hands to the application. */
extern struct py32_meta g_meta;
extern uint8_t g_slot_valid[2];
extern uint8_t g_active;                  /* 0 = slot A, 1 = slot B */
extern struct py32_img_hdr g_slot_hdr[2];
extern uint8_t g_reset_cause;
extern volatile struct py32_bootram *const g_br;

void meta_load(void);                     /* g_meta <- the newer valid page, or defaults */
int meta_store(struct py32_meta *m);      /* seq++ , erase the other page, write, read back */
int image_check(uint32_t slot_base);      /* header + CRC; fills g_slot_hdr[slot] */
int sys_reg_read8(uint8_t r, int in_boot, uint8_t *v);

#endif
