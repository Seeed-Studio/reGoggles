/*
 * i2c_slave — the Wire slave transport: register-pointer protocol, the
 * combined-transaction fix, and the stuck-bus self-heal.
 *
 * Everything here runs in interrupt context except i2c_poll(), so no path
 * may block or touch flash.
 */
#ifndef RG_I2C_SLAVE_H
#define RG_I2C_SLAVE_H

#include <Arduino.h>

void i2c_begin(uint8_t addr);
void i2c_poll(void);      /* self-heal check; call every loop pass */
void i2c_reinit(void);

#endif /* RG_I2C_SLAVE_H */