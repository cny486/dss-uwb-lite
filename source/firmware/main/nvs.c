/*
*
*   -保存设备UUID
*
*   -保存设备的初始化数字电位计值，包括是否调平或是否有设置触发阈值

要不要设计成一个NVS区保存所有信息
包括上次连接的wifi信息
UUID
数字电位计值（一级增益和二级增益）

flag用来标记设备启动状态
*
*/
#include "nvs.h"
#include <string.h>
#include "dss_str.h"
#include "system_state.h"
#include "freertos/semphr.h"
#include "esp_log.h"

static portMUX_TYPE s_cache_lock = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t s_params_lock;
static uint8_t s_uuid_cache[32];
static bool s_uuid_valid;
static device_saved_sleep_t s_saved_sleep;
static bool s_saved_sleep_valid;
static bool s_ir_wakeup_enabled = true;

bool nvs_ir_wakeup_enabled(void)
{
    portENTER_CRITICAL(&s_cache_lock);
    bool enabled = s_ir_wakeup_enabled;
    portEXIT_CRITICAL(&s_cache_lock);
    return enabled;
}

static void cache_ir_wakeup(bool enabled)
{
    portENTER_CRITICAL(&s_cache_lock);
    s_ir_wakeup_enabled = enabled;
    portEXIT_CRITICAL(&s_cache_lock);
}

esp_err_t nvs_set_ir_wakeup_enabled(bool enabled)
{
    if (s_params_lock == NULL) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_params_lock, portMAX_DELAY);
    nvs_handle_t handle;
    esp_err_t err = nvs_open("storage", NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        err = nvs_set_u8(handle, "ir_wakeup", enabled ? 1 : 0);
        if (err == ESP_OK) err = nvs_commit(handle);
        if (err == ESP_OK) cache_ir_wakeup(enabled);
        nvs_close(handle);
    }
    xSemaphoreGive(s_params_lock);
    return err;
}

static void cache_uuid(bool valid)
{
    portENTER_CRITICAL(&s_cache_lock);
    extern uint8_t UUID[32];
    memcpy(s_uuid_cache, UUID, 32);
    s_uuid_valid = valid;
    portEXIT_CRITICAL(&s_cache_lock);
}

static void cache_saved_sleep(const nvs_param_t *params, bool valid)
{
    portENTER_CRITICAL(&s_cache_lock);
    s_saved_sleep_valid = valid;
    if (valid) s_saved_sleep = (device_saved_sleep_t){
        .sleep_after_s = params->sleep_after_boot_s,
        .wakeup_after_s = params->wakeup_after_sleep_s,
    };
    portEXIT_CRITICAL(&s_cache_lock);
}

esp_err_t nvs_get_uuid(uint8_t out[32])
{
    if (out == NULL) return ESP_ERR_INVALID_ARG;
    portENTER_CRITICAL(&s_cache_lock);
    bool valid = s_uuid_valid;
    if (valid) memcpy(out, s_uuid_cache, 32);
    portEXIT_CRITICAL(&s_cache_lock);
    return valid ? ESP_OK : ESP_ERR_INVALID_STATE;
}

static bool uuid_text_is_broadcast(const char *text, size_t length)
{
    /* dss-<4..6 digit batch>-<1..16 char sensor version>-<B/b>-<6 digits> */
    if (length < 19 || length > UUID_L || memcmp(text, "dss-", 4) != 0)
        return false;
    size_t batch_end = 4;
    while (batch_end < length && text[batch_end] >= '0' && text[batch_end] <= '9')
        ++batch_end;
    if (batch_end < 8 || batch_end > 10 || text[batch_end] != '-') return false;

    size_t role = length - 8;
    if (role <= batch_end + 2 || role - batch_end - 2 > 16 ||
        text[role - 1] != '-' || (text[role] != 'B' && text[role] != 'b') ||
        text[role + 1] != '-') return false;
    for (size_t i = batch_end + 1; i < role - 1; ++i) {
        char c = text[i];
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
              (c >= 'a' && c <= 'z') || c == '_' || c == '-')) return false;
    }
    for (size_t i = role + 2; i < length; ++i) {
        if (text[i] < '0' || text[i] > '9') return false;
    }
    return true;
}

bool nvs_uuid_is_broadcast(void)
{
    uint8_t raw[UUID_L];
    if (nvs_get_uuid(raw) != ESP_OK) return false;

    /* Also accept a plain ASCII UUID with trailing NUL padding. */
    size_t end = 0;
    while (end < sizeof(raw) && raw[end] >= 0x20 && raw[end] <= 0x7e) ++end;
    if (end > 0) {
        size_t padding = end;
        while (padding < sizeof(raw) && raw[padding] == 0) ++padding;
        if (padding == sizeof(raw))
            return uuid_text_is_broadcast((const char *)raw, end);
    }

    /* Host/NVS generator encoding: right aligned, numeric digits 0..9,
     * final six serial digits packed into bytes 29..31 as BCD. Bytes
     * 26..28 retain the original first three serial digits. */
    for (size_t i = 29; i < sizeof(raw); ++i) {
        if ((raw[i] >> 4) > 9 || (raw[i] & 0x0f) > 9) return false;
    }
    if (raw[26] != (raw[29] >> 4) || raw[27] != (raw[29] & 0x0f) ||
        raw[28] != (raw[30] >> 4)) return false;

    size_t start = 0;
    while (start < 26 && raw[start] == 0) ++start;
    char text[UUID_L];
    size_t length = 0;
    for (size_t i = start; i < 26; ++i) {
        uint8_t c = raw[i];
        if (c <= 9) text[length++] = (char)('0' + c);
        else if (c >= 0x20 && c <= 0x7e) text[length++] = (char)c;
        else return false;
    }
    for (size_t i = 29; i < sizeof(raw); ++i) {
        text[length++] = (char)('0' + (raw[i] >> 4));
        text[length++] = (char)('0' + (raw[i] & 0x0f));
    }
    return uuid_text_is_broadcast(text, length);
}

esp_err_t nvs_get_saved_sleep_config(device_saved_sleep_t *out)
{
    if (out == NULL) return ESP_ERR_INVALID_ARG;
    portENTER_CRITICAL(&s_cache_lock);
    device_saved_sleep_t value = s_saved_sleep;
    bool valid = s_saved_sleep_valid;
    portEXIT_CRITICAL(&s_cache_lock);
    if (!valid || (value.sleep_after_s > 0 && value.sleep_after_s < 60))
        return ESP_ERR_INVALID_STATE;
    *out = value;
    return ESP_OK;
}

//------------------//
//-----全局变量-----//
//-----------------//
nvs_handle_t my_handle;     //nvs操作句柄
uint8_t UUID[32];           //从NVS里读出UUID并存起来UUID

//------------------//
//-----外部变量------//
//------------------//

//------------------//
//------主要函数-----//
//------------------//
//打开NVS命名空间，检查是否存在UID
void nvs_open_check(){

    esp_err_t err = nvs_open("UUID", NVS_READWRITE, &my_handle);
    if (err != ESP_OK) {
        printf("fail to open nvs\n");
        //return 0;
    }else{
        uint8_t uid_get[UUID_L];
        size_t length = sizeof(uid_get);
        err = nvs_get_blob(my_handle, "uuid", uid_get, &length);
        if(err == ESP_OK){
            //打印uid值    	
    	    printf("UUID = ");
            for (int i = 0; i < length; i++) {
                printf("%02X ", uid_get[i]);  // 按16进制打印
            }
            printf("\n");
            nvs_close(my_handle);
   	 	}else{
            printf("no uid value in nvs\n");
            //nvs_write_uid();
            nvs_close(my_handle);
        }

    }
    
}

// 打开NVS并读取UUID到全局 UUID[32]
esp_err_t nvs_read_uuid(void) {
    memset(UUID, 0, sizeof(UUID));
    cache_uuid(false);
    esp_err_t err = nvs_open("UUID", NVS_READONLY, &my_handle);
    if (err != ESP_OK) {
        // 若命名空间不存在或尚未初始化，返回错误
        memset(UUID, 0, sizeof(UUID));
        return err;
    }

    // 先获取长度以避免 ESP_ERR_NVS_INVALID_LENGTH
    size_t length = 0;
    err = nvs_get_blob(my_handle, "uuid", NULL, &length);
    if (err != ESP_OK) {
        memset(UUID, 0, sizeof(UUID));
        nvs_close(my_handle);
        return err;
    }

    // 校验长度，必须不超过本地缓冲区
    if (length > sizeof(UUID) || length == 0) {
        memset(UUID, 0, sizeof(UUID));
        nvs_close(my_handle);
        return ESP_ERR_NVS_INVALID_LENGTH;
    }

    // 读取到固定缓冲区
    size_t read_len = sizeof(UUID);
    err = nvs_get_blob(my_handle, "uuid", UUID, &read_len);
    if (err == ESP_OK) {
        cache_uuid(true);
    } else {
        memset(UUID, 0, sizeof(UUID));
    }

    nvs_close(my_handle);
    return err;
}

void nvs_write_uuid(){
    /* UUID is already accepted into RAM by the protocol; persist separately. */
    cache_uuid(true);
    //不用打开nvs，因为前置函数已经打开了，纯粹屎山
    esp_err_t err = nvs_open("UUID", NVS_READWRITE, &my_handle);
    if (err != ESP_OK) {
        printf("fail to open nvs\n");
        return ;
    }

    size_t length = sizeof(UUID);
    err = nvs_set_blob(my_handle, "uuid", UUID, length);
    if(err == ESP_OK){
        err = nvs_commit(my_handle);
        //nvs_close(my_handle);
        printf("write uuid %s!\n", err == ESP_OK ? "success" : "fail");
    }else{
        printf("write uuid fail!\n");
    }
    nvs_close(my_handle);
}

// 写入
// fix it 将这个结构体换成dss结构体
esp_err_t save_params_to_nvs()
{
    if (s_params_lock == NULL) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_params_lock, portMAX_DELAY);
    printf("save the key para to nvs!\n");
    nvs_handle_t handle;
    esp_err_t err = nvs_open("storage", NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        xSemaphoreGive(s_params_lock);
        return err;
    }
/*
    nvs_param_t p = {
        .flag = flag,
        .flag2 = flag2,
        .tpl_v1 = v1,
        .tpl_v2 = v2,
        .tpl_v3 = v3,
        .tpl_v4 = v4,
    };
    */

    nvs_param_t persistent;
    err = system_state_get_persistent(&persistent);
    if (err == ESP_OK) err = nvs_set_blob(handle, "params", &persistent, sizeof(persistent));
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    if (err == ESP_OK) cache_saved_sleep(&persistent, true);
    nvs_close(handle);
    xSemaphoreGive(s_params_lock);
    return err;
}

// 读取
esp_err_t load_params_from_nvs(nvs_param_t *out)
{
    if (out == NULL) return ESP_ERR_INVALID_ARG;
    /* First call is boot-owned, before other tasks can save parameters. */
    if (s_params_lock == NULL) s_params_lock = xSemaphoreCreateMutex();
    if (s_params_lock == NULL) return ESP_ERR_NO_MEM;
    xSemaphoreTake(s_params_lock, portMAX_DELAY);
    cache_ir_wakeup(true);
    nvs_handle_t handle;
    esp_err_t err = nvs_open("storage", NVS_READONLY, &handle);
    if (err != ESP_OK) {
        xSemaphoreGive(s_params_lock);
        return err;
    }

    uint8_t ir_wakeup = 1;
    esp_err_t ir_err = nvs_get_u8(handle, "ir_wakeup", &ir_wakeup);
    if (ir_err == ESP_OK && ir_wakeup <= 1) {
        cache_ir_wakeup(ir_wakeup != 0);
    } else if (ir_err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW("NVS", "Invalid IR wakeup setting (%s, value=%u); using enabled",
                 esp_err_to_name(ir_err), (unsigned)ir_wakeup);
    }

    size_t len = sizeof(*out);
    err = nvs_get_blob(handle, "params", out, &len);
    if (err == ESP_OK && len == sizeof(*out)) cache_saved_sleep(out, true);
    nvs_close(handle);
    xSemaphoreGive(s_params_lock);
    return err;
}
