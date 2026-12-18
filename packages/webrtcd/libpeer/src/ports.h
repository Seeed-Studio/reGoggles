#ifndef PORTS_H_
#define PORTS_H_

#include <stdlib.h>
#include "address.h"

int ports_resolve_addr(const char* host, Address* addr);

int ports_resolve_mdns_host(const char* host, Address* addr);

int ports_get_host_addr(Address* addr, const char* iface_prefix);

/* Iterate UP+RUNNING non-loopback IPv4 interfaces by index; returns 0 when done. */
int ports_get_host_addr_ex(Address* addr, int index);

uint32_t ports_get_epoch_time();

void ports_sleep_ms(int ms);

#endif  // PORTS_H_
