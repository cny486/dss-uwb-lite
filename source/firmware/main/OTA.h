#ifndef _OTA_H_
#define _OTA_H_

#include <string.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_system.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_app_format.h"
#include "esp_http_client.h"
#include "esp_flash_partitions.h"
#include "esp_partition.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "driver/gpio.h"
//#include "protocol_examples_common.h"
#include "errno.h"
#include "net_utils_ls.h"


#define CONFIG_EXAMPLE_SKIP_VERSION_CHECK true

void check_running_ota_info();
void http_ota(void);
void sd_ota_upgrade(void);
void ota_tcp_to_sd_task(void *arg);
void send_firmware_version(void);

/* Each queued OTA packet owns its payload.  The parser may therefore consume
 * its TCP reassembly buffer immediately after this call returns. */
typedef struct {
    uint32_t sequence;
    size_t length;
    uint8_t *data;
} ota_tcp_packet_t;

bool ota_tcp_enqueue_packet(uint32_t sequence, const uint8_t *data, size_t length);

extern QueueHandle_t ota_tcp_t;

#endif
