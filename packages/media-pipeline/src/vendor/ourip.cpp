/* Shadow of GroupsockHelper's ourIPAddress(): the vendor version runs a
 * multicast-loopback self-test whose select() waits 5s on this NCM
 * point-to-point link (no multicast route) — and the failed result is
 * not cached, so every RTSP DESCRIBE pays 5s (== VLC's request timeout,
 * bench 2026-10-12). Our override answers instantly from the pinned
 * interface address. Linked before libTinyServer; first definition of
 * this free function wins for every caller in the library. */
#include "GroupsockHelper.hh"
#include <stdio.h>

netAddressBits ourIPAddress(UsageEnvironment& env)
{
    (void)env;
    static netAddressBits addr = 0;
    if (addr == 0) {
        addr = our_inet_addr("192.168.9.1");   /* the device address */
        fprintf(stderr, "[ourIPAddress] shadow: instant 0x%x (5s probe skipped)\n",
                (unsigned)addr);
    }
    return addr;
}
