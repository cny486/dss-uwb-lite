#ifndef TCP_PROTOCOL_H
#define TCP_PROTOCOL_H

#include <stddef.h>
#include <stdint.h>
#include "tcp_transport.h"

void tcp_protocol_task(void *arg);
void tcp_protocol_reset(void);
uint32_t tcp_protocol_connection_epoch(void);

#endif
