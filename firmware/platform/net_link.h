/* net.h over the MCU link (UI side). */
#ifndef COMP_NET_LINK_H
#define COMP_NET_LINK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void netlink_init(void (*send_frame)(const uint8_t *frame, size_t n));
bool netlink_on_frame(uint8_t type, const uint8_t *payload, size_t len);   /* false: not a network message */

#endif
