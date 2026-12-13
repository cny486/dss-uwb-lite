#ifndef SD_TX_DIAGNOSTICS_H
#define SD_TX_DIAGNOSTICS_H

#include <stddef.h>
#include <stdint.h>

#define SD_TX_DIAGNOSTICS_ENABLED 1
typedef enum { SD_DIAG_SD, SD_DIAG_TX, SD_DIAG_RX, SD_DIAG_PARSE } sd_diag_domain;
void sd_tx_diag_begin(void);
void sd_tx_diag_end(int result);
void sd_tx_diag_stage(sd_diag_domain domain, const char *stage);
void sd_tx_diag_packet(uint32_t transfer, uint32_t packet, uint32_t total);
void sd_tx_diag_frame(size_t length);
void sd_tx_diag_send_enter(int socket, size_t requested, int flags);
void sd_tx_diag_send_return(int result, int error);
void sd_tx_diag_recv_return(int result, int error);
void sd_tx_diag_connection(int socket);
void sd_tx_diag_disconnected(void);

#endif
