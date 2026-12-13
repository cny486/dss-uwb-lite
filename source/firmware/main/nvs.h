#ifndef _NVS_H_
#define _NVS_H_

#include <stddef.h>
#include <stdint.h>
#include "nvs_flash.h"
#include "device_status.h"

#include "constchar.h"
#define UUID_L 32
#define UUID_K "UUID"

void nvs_open_check();
void nvs_write_uuid();

//持久化保存网络选择、数字电位器位置和自动睡眠配置
typedef struct {
    bool    flag;
    bool    flag2; /* extended persistent fields have been initialized */
    int     flag3;
    int     flag4;
    uint8_t tpl_v1; /* TPL0401A gain wiper */
    uint8_t tpl_v2; /* TPL1401 gain position */
    uint8_t tpl_v3;
    uint8_t tpl_v4;
    uint64_t station_average_value;
    uint32_t sleep_after_boot_s;
    uint32_t wakeup_after_sleep_s;
} nvs_param_t;

/* The two sleep fields must remain append-only so a 24-byte legacy blob can
 * still be read into the initialized prefix of the new structure. */
_Static_assert(offsetof(nvs_param_t, sleep_after_boot_s) == 24,
               "sleep_after_boot_s must follow the legacy NVS layout");
_Static_assert(offsetof(nvs_param_t, wakeup_after_sleep_s) == 28,
               "wakeup_after_sleep_s must remain the final NVS field");
_Static_assert(sizeof(nvs_param_t) == 32,
               "unexpected nvs_param_t layout");

// 读取 NVS 中的 UUID 到全局 UUID[32]，返回 esp_err_t 状态
esp_err_t nvs_read_uuid(void);
esp_err_t save_params_to_nvs();
esp_err_t load_params_from_nvs(nvs_param_t *out);
/* Read RAM snapshots; neither function opens or writes NVS. */
esp_err_t nvs_get_uuid(uint8_t out[32]);
/* Validate the modern UUID format and identify the B/b device type. */
bool nvs_uuid_is_broadcast(void);
esp_err_t nvs_get_saved_sleep_config(device_saved_sleep_t *out);
/* Separate storage/ir_wakeup u8 key; absent on older devices means enabled.
 * Getter reads RAM; setter commits NVS before publishing the new value. */
bool nvs_ir_wakeup_enabled(void);
esp_err_t nvs_set_ir_wakeup_enabled(bool enabled);

#endif
