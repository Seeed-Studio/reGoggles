#ifndef I2C_SLAVE_H
#define I2C_SLAVE_H

#include <stdint.h>

/* I2C1 slave at 0x11 on PA9/PA10: the register-file "mailbox" both images
 * answer on. Shared by the bootloader and the application; the register
 * model itself is provided by the image through the hooks below. */

struct slave_diag {
    volatile uint16_t wr_txn, rd_txn;
    volatile uint8_t recoveries;         /* I2C1 re-inits (watchdog + canary + idle) */
    volatile uint8_t rearms;             /* comparator PE 0->1 re-arms */
    volatile uint8_t berr, arlo, ovr;    /* I2C1 error flags seen */
};

extern volatile struct slave_diag g_sdiag;
extern volatile uint32_t g_ms;           /* defined in sys.c */

void slave_init(void);
void slave_service(void);                /* main loop: watchdog, self-heal, re-arm */
uint32_t slave_idle_ms(void);            /* ms since the last transaction edge */

/* provided by the image */
uint8_t slave_reg_read8(uint8_t r);
void slave_reg_write8(uint8_t r, uint8_t v);
int slave_rx_park(uint8_t r);            /* write pointer stays here (burst register) */
uint8_t slave_tx_park(void);             /* read pointer stops here (0 = none) */
void slave_on_read_start(void);          /* a master read transaction began */

#endif
