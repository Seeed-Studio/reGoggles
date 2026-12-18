/*
 * regs — the register map: one dispatcher shared by the wire layer.
 *
 * Pure translation between register numbers and the config/hal layers. It
 * performs no blocking work; commands that need flash (config commit, CPU
 * reset) only set state and are carried out by loop() via cfg_service().
 */
#ifndef RG_REGS_H
#define RG_REGS_H

#include <Arduino.h>

void    regs_begin(void);          /* cache the boot metadata once */
void    regs_confirm_boot(uint8_t running_slot);  /* clear pending-upgrade */
uint8_t regs_read(uint8_t reg);
void    regs_write(uint8_t reg, uint8_t val);

#endif /* RG_REGS_H */