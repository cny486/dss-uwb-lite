#include "OTA.h"
#include "sdcard.h"
#include "system_state.h"

#if CONFIG_EXAMPLE_CONNECT_WIFI
#include "esp_wifi.h"
#endif

#include <sys/stat.h>
#include <errno.h>
#include <stdlib.h>

#define BUFFSIZE 1024
#define HASH_LEN 32 /* SHA-256 digest length */

static const char *TAG = "ota";
/*an ota data write buffer ready to write to the flash*/
static char ota_write_data[BUFFSIZE + 1] = { 0 };
extern const uint8_t server_cert_pem_start[] asm("_binary_ca_cert_pem_start");
extern const uint8_t server_cert_pem_end[] asm("_binary_ca_cert_pem_end");

// 外部变量声明 - 从 sdcard.c
extern char ota_write_path[64];
extern TCP_data_queue *tcp_outgoing_queue;

#define OTA_URL_SIZE 256

static void http_cleanup(esp_http_client_handle_t client)
{
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
}
//内部出错后推出任务
static void __attribute__((noreturn)) task_fatal_error(void)//__attribute__
{
    ESP_LOGE(TAG, "Exiting task due to fatal error...");
    (void)vTaskDelete(NULL);

    while (1) {
        ;
    }

}

static void print_sha256 (const uint8_t *image_hash, const char *label)
{
    char hash_print[HASH_LEN * 2 + 1];
    hash_print[HASH_LEN * 2] = 0;
    for (int i = 0; i < HASH_LEN; ++i) {
        sprintf(&hash_print[i * 2], "%02x", image_hash[i]);
    }
    ESP_LOGI(TAG, "%s: %s", label, hash_print);
}

static void infinite_loop(void)
{
    int i = 0;
    ESP_LOGI(TAG, "When a new firmware is available on the server, press the reset button to download it");
    while(1) {
        ESP_LOGI(TAG, "Waiting for a new firmware ... %d", ++i);
        vTaskDelay(2000 / portTICK_PERIOD_MS);
    }
}

static void ota_example_task(void *pvParameter)
{
    esp_err_t err;
    /* update handle : set by esp_ota_begin(), must be freed via esp_ota_end() */
    esp_ota_handle_t update_handle = 0 ;
    const esp_partition_t *update_partition = NULL;

    ESP_LOGI(TAG, "Starting OTA example task");

    //esp_partition_t
    //确认当前运行的分区表和初始化时的分区表
    const esp_partition_t *configured = esp_ota_get_boot_partition();
    const esp_partition_t *running = esp_ota_get_running_partition();

    if (configured != running) {
        ESP_LOGW(TAG, "Configured OTA boot partition at offset 0x%08"PRIx32", but running from offset 0x%08"PRIx32,
                 configured->address, running->address);
        ESP_LOGW(TAG, "(This can happen if either the OTA boot data or preferred boot image become corrupted somehow.)");
    }
    ESP_LOGI(TAG, "Running partition type %d subtype %d (offset 0x%08"PRIx32")",
             running->type, running->subtype, running->address);



//初始化http
    esp_http_client_config_t config = {
        .url = "https://192.168.2.106:8070/hello_world.bin",
        .cert_pem = (char *)server_cert_pem_start,
        .timeout_ms = 5000,
        .keep_alive_enable = true,
    };

#ifdef CONFIG_EXAMPLE_FIRMWARE_UPGRADE_URL_FROM_STDIN
    char url_buf[OTA_URL_SIZE];
    if (strcmp(config.url, "FROM_STDIN") == 0) {
        example_configure_stdin_stdout();
        fgets(url_buf, OTA_URL_SIZE, stdin);
        int len = strlen(url_buf);
        url_buf[len - 1] = '\0';
        config.url = url_buf;
    } else {
        ESP_LOGE(TAG, "Configuration mismatch: wrong firmware upgrade image url");
        abort();
    }
#endif

#ifdef CONFIG_EXAMPLE_SKIP_COMMON_NAME_CHECK
    config.skip_cert_common_name_check = true;
#endif

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL) {
        ESP_LOGE(TAG, "Failed to initialise HTTP connection");
        task_fatal_error();
    }
    err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to open HTTP connection: %s", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        task_fatal_error();
    }
    esp_http_client_fetch_headers(client);

//获取下一个上传的分区表
    update_partition = esp_ota_get_next_update_partition(NULL);
    assert(update_partition != NULL);
    ESP_LOGI(TAG, "Writing to partition subtype %d at offset 0x%"PRIx32,
             update_partition->subtype, update_partition->address);

    int binary_file_length = 0;
    /*deal with all receive packet*/
    bool image_header_was_checked = false;
    while (1) {
        //读取一次http，并写入分区
        int data_read = esp_http_client_read(client, ota_write_data, BUFFSIZE);

        if (data_read < 0) {
            ESP_LOGE(TAG, "Error: SSL data read error");
            http_cleanup(client);
            task_fatal_error();
        } else if (data_read > 0) {
            if (image_header_was_checked == false) {
                esp_app_desc_t new_app_info;
                if (data_read > sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t)) {
                    // check current version with downloading
                    memcpy(&new_app_info, &ota_write_data[sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t)], sizeof(esp_app_desc_t));
                    ESP_LOGI(TAG, "New firmware version: %s", new_app_info.version);

                    esp_app_desc_t running_app_info;
                    if (esp_ota_get_partition_description(running, &running_app_info) == ESP_OK) {
                        ESP_LOGI(TAG, "Running firmware version: %s", running_app_info.version);
                    }

                    const esp_partition_t* last_invalid_app = esp_ota_get_last_invalid_partition();
                    esp_app_desc_t invalid_app_info;
                    if (esp_ota_get_partition_description(last_invalid_app, &invalid_app_info) == ESP_OK) {
                        ESP_LOGI(TAG, "Last invalid firmware version: %s", invalid_app_info.version);
                    }

                    // check current version with last invalid partition
                    if (last_invalid_app != NULL) {
                        if (memcmp(invalid_app_info.version, new_app_info.version, sizeof(new_app_info.version)) == 0) {
                            ESP_LOGW(TAG, "New version is the same as invalid version.");
                            ESP_LOGW(TAG, "Previously, there was an attempt to launch the firmware with %s version, but it failed.", invalid_app_info.version);
                            ESP_LOGW(TAG, "The firmware has been rolled back to the previous version.");
                            http_cleanup(client);
                            infinite_loop();
                        }
                    }

#ifndef CONFIG_EXAMPLE_SKIP_VERSION_CHECK//检查读取版本是否和当前版本相同
                    if (memcmp(new_app_info.version, running_app_info.version, sizeof(new_app_info.version)) == 0) {
                        ESP_LOGW(TAG, "Current running version is the same as a new. We will not continue the update.");
                        http_cleanup(client);
                        infinite_loop();
                    }
#endif

                    image_header_was_checked = true;

                    err = esp_ota_begin(update_partition, OTA_WITH_SEQUENTIAL_WRITES, &update_handle);  //开始准备往某个分区写新固件
                    if (err != ESP_OK) {
                        ESP_LOGE(TAG, "esp_ota_begin failed (%s)", esp_err_to_name(err));
                        http_cleanup(client);
                        esp_ota_abort(update_handle);
                        task_fatal_error();
                    }
                    ESP_LOGI(TAG, "esp_ota_begin succeeded");
                } else {
                    ESP_LOGE(TAG, "received package is not fit len");
                    http_cleanup(client);
                    esp_ota_abort(update_handle);
                    task_fatal_error();
                }
            }
            err = esp_ota_write( update_handle, (const void *)ota_write_data, data_read);           //
            if (err != ESP_OK) {
                http_cleanup(client);
                esp_ota_abort(update_handle);
                task_fatal_error();
            }
            binary_file_length += data_read;
            ESP_LOGD(TAG, "Written image length %d", binary_file_length);
        } else if (data_read == 0) {
           /*
            * As esp_http_client_read never returns negative error code, we rely on
            * `errno` to check for underlying transport connectivity closure if any
            */
            if (errno == ECONNRESET || errno == ENOTCONN) {
                ESP_LOGE(TAG, "Connection closed, errno = %d", errno);
                break;
            }
            if (esp_http_client_is_complete_data_received(client) == true) {
                ESP_LOGI(TAG, "Connection closed");
                break;
            }
        }
    }
    //写入完毕
    ESP_LOGI(TAG, "Total Write binary data length: %d", binary_file_length);
    if (esp_http_client_is_complete_data_received(client) != true) {
        ESP_LOGE(TAG, "Error in receiving complete file");
        http_cleanup(client);
        esp_ota_abort(update_handle);
        task_fatal_error();
    }
    
    err = esp_ota_end(update_handle);                                                           //固件写入完毕
    if (err != ESP_OK) {
        if (err == ESP_ERR_OTA_VALIDATE_FAILED) {
            ESP_LOGE(TAG, "Image validation failed, image is corrupted");
        } else {
            ESP_LOGE(TAG, "esp_ota_end failed (%s)!", esp_err_to_name(err));
        }
        http_cleanup(client);
        task_fatal_error();
    }

    err = esp_ota_set_boot_partition(update_partition);                                         //设置更新完的分区为启动分区
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_set_boot_partition failed (%s)!", esp_err_to_name(err));
        http_cleanup(client);
        task_fatal_error();
    }
    ESP_LOGI(TAG, "Prepare to restart system!");
    esp_restart();                                                                              //重启
    return ;
}

static bool diagnostic(void)
{
    gpio_config_t io_conf;
    io_conf.intr_type    = GPIO_INTR_DISABLE;
    io_conf.mode         = GPIO_MODE_INPUT;
    io_conf.pin_bit_mask = (1ULL << 4);
    io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io_conf.pull_up_en   = GPIO_PULLUP_ENABLE;
    gpio_config(&io_conf);

    ESP_LOGI(TAG, "Diagnostics (5 sec)...");
    vTaskDelay(5000 / portTICK_PERIOD_MS);

    bool diagnostic_is_ok = gpio_get_level(4);

    gpio_reset_pin(4);
    return diagnostic_is_ok;
}

void http_ota(void)
{
    ESP_LOGI(TAG, "OTA example app_main start");

    uint8_t sha_256[HASH_LEN] = { 0 };
    esp_partition_t partition;//原来如此

    // get sha256 digest for the partition table
    partition.address   = ESP_PARTITION_TABLE_OFFSET;
    partition.size      = ESP_PARTITION_TABLE_MAX_LEN;
    partition.type      = ESP_PARTITION_TYPE_DATA;
    esp_partition_get_sha256(&partition, sha_256);
    print_sha256(sha_256, "SHA-256 for the partition table: ");

    // get sha256 digest for bootloader
    partition.address   = ESP_BOOTLOADER_OFFSET;
    partition.size      = ESP_PARTITION_TABLE_OFFSET;
    partition.type      = ESP_PARTITION_TYPE_APP;
    esp_partition_get_sha256(&partition, sha_256);
    print_sha256(sha_256, "SHA-256 for bootloader: ");

    // get sha256 digest for running partition
    esp_partition_get_sha256(esp_ota_get_running_partition(), sha_256);
    print_sha256(sha_256, "SHA-256 for current firmware: ");

    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t ota_state;
    if (esp_ota_get_state_partition(running, &ota_state) == ESP_OK) {
        if (ota_state == ESP_OTA_IMG_PENDING_VERIFY) {
            // run diagnostic function ...
            bool diagnostic_is_ok = diagnostic();//这是一个验证
            if (diagnostic_is_ok) {
                ESP_LOGI(TAG, "Diagnostics completed successfully! Continuing execution ...");
                esp_ota_mark_app_valid_cancel_rollback();
            } else {
                ESP_LOGE(TAG, "Diagnostics failed! Start rollback to the previous version ...");
                esp_ota_mark_app_invalid_rollback_and_reboot();
            }
        }
    }
//这里加上连接wifi？似乎不需要，因为主程序已经有了
    xTaskCreate(&ota_example_task, "ota_example_task", 8192, NULL, 5, NULL);
}

void check_running_ota_info(){

    uint8_t sha_256[HASH_LEN] = { 0 };
    esp_partition_t partition;//原来如此

    // get sha256 digest for the partition table
    partition.address   = ESP_PARTITION_TABLE_OFFSET;
    partition.size      = ESP_PARTITION_TABLE_MAX_LEN;
    partition.type      = ESP_PARTITION_TYPE_DATA;
    esp_partition_get_sha256(&partition, sha_256);
    print_sha256(sha_256, "SHA-256 for the partition table: ");

    // get sha256 digest for bootloader
    partition.address   = ESP_BOOTLOADER_OFFSET;
    partition.size      = ESP_PARTITION_TABLE_OFFSET;
    partition.type      = ESP_PARTITION_TYPE_APP;
    esp_partition_get_sha256(&partition, sha_256);
    print_sha256(sha_256, "SHA-256 for bootloader: ");

    // get sha256 digest for running partition
    esp_partition_get_sha256(esp_ota_get_running_partition(), sha_256);
    print_sha256(sha_256, "SHA-256 for current firmware: ");

    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t ota_state;
    if (esp_ota_get_state_partition(running, &ota_state) == ESP_OK) {
        switch (ota_state) {
            case ESP_OTA_IMG_NEW:
                ESP_LOGI(TAG, "OTA State: NEW - First boot after OTA update, not yet validated");
                ESP_LOGW(TAG, "This state should not occur in normal operation");
                break;
                
            case ESP_OTA_IMG_PENDING_VERIFY:
                ESP_LOGI(TAG, "OTA State: PENDING_VERIFY - Waiting for validation");
                // run diagnostic function ...
                bool diagnostic_is_ok = 1;//这是一个验证
                if (diagnostic_is_ok) {
                    ESP_LOGI(TAG, "Diagnostics completed successfully! Continuing execution ...");
                    esp_ota_mark_app_valid_cancel_rollback();
                    ESP_LOGI(TAG, "OTA update validated and confirmed");
                } else {
                    ESP_LOGE(TAG, "Diagnostics failed! Start rollback to the previous version ...");
                    esp_ota_mark_app_invalid_rollback_and_reboot();
                }
                break;
                
            case ESP_OTA_IMG_VALID:
                ESP_LOGI(TAG, "OTA State: VALID - Application has been validated and confirmed");
                ESP_LOGI(TAG, "System is running stable firmware");
                break;
                
            case ESP_OTA_IMG_INVALID:
                ESP_LOGE(TAG, "OTA State: INVALID - Application marked as invalid");
                ESP_LOGE(TAG, "This partition should not be running!");
                ESP_LOGE(TAG, "System may rollback on next restart");
                break;
                
            case ESP_OTA_IMG_ABORTED:
                ESP_LOGW(TAG, "OTA State: ABORTED - OTA update was aborted");
                ESP_LOGW(TAG, "Previous OTA attempt was cancelled");
                break;
                
            case ESP_OTA_IMG_UNDEFINED:
                ESP_LOGW(TAG, "OTA State: UNDEFINED - State not set or corrupted");
                ESP_LOGW(TAG, "OTA data may be corrupted, consider reflashing");
                break;
                
            default:
                ESP_LOGW(TAG, "OTA State: UNKNOWN (%d) - Unrecognized state", ota_state);
                break;
        }
    } else {
        ESP_LOGE(TAG, "Failed to get OTA state for running partition");
        ESP_LOGE(TAG, "OTA data partition may be corrupted");
    }
}

//====================================================================
// SD卡OTA升级任务 - 从SD卡固定路径读取固件并升级
//====================================================================

#define SD_OTA_FIRMWARE_PATH "/sdcard/OTA.bin"

static void sd_ota_task(void *pvParameter)
{
    esp_err_t err;
    /* update handle : set by esp_ota_begin(), must be freed via esp_ota_end() */
    esp_ota_handle_t update_handle = 0;
    const esp_partition_t *update_partition = NULL;

    ESP_LOGI(TAG, "Starting SD Card OTA task");

    // 确认当前运行的分区表和初始化时的分区表
    const esp_partition_t *configured = esp_ota_get_boot_partition();
    const esp_partition_t *running = esp_ota_get_running_partition();

    if (configured != running) {
        ESP_LOGW(TAG, "Configured OTA boot partition at offset 0x%08"PRIx32", but running from offset 0x%08"PRIx32,
                 configured->address, running->address);
        ESP_LOGW(TAG, "(This can happen if either the OTA boot data or preferred boot image become corrupted somehow.)");
    }
    ESP_LOGI(TAG, "Running partition type %d subtype %d (offset 0x%08"PRIx32")",
             running->type, running->subtype, running->address);

    // 打开SD卡中的固件文件
    ESP_LOGI(TAG, "Opening firmware file: %s", ota_write_path);
    //if (xSemaphoreTake(sdcard_mutex, portMAX_DELAY)) 
    FILE *firmware_file = fopen(ota_write_path, "rb");
    if (firmware_file == NULL) {
        ESP_LOGE(TAG, "Failed to open firmware file: %s", ota_write_path);
        ESP_LOGE(TAG, "Error: %s (errno=%d)", strerror(errno), errno);
        task_fatal_error();
    }

    // 获取文件大小
    fseek(firmware_file, 0, SEEK_END);
    long file_size = ftell(firmware_file);
    fseek(firmware_file, 0, SEEK_SET);
    
    if (file_size <= 0) {
        ESP_LOGE(TAG, "Invalid firmware file size: %ld bytes", file_size);
        fclose(firmware_file);
        task_fatal_error();
    }
    ESP_LOGI(TAG, "Firmware file size: %ld bytes", file_size);

    // 获取下一个上传的分区表
    update_partition = esp_ota_get_next_update_partition(NULL);
    assert(update_partition != NULL);
    ESP_LOGI(TAG, "Writing to partition subtype %d at offset 0x%"PRIx32,
             update_partition->subtype, update_partition->address);

    int binary_file_length = 0;
    /*deal with all receive packet*/
    bool image_header_was_checked = false;
    
    while (1) {
        // 从SD卡读取数据
        int data_read = fread(ota_write_data, 1, BUFFSIZE, firmware_file);

        if (data_read < 0) {
            ESP_LOGE(TAG, "Error: File read error");
            fclose(firmware_file);
            task_fatal_error();
        } else if (data_read > 0) {
            if (image_header_was_checked == false) {
                esp_app_desc_t new_app_info;
                if (data_read > sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t)) {
                    // check current version with downloading
                    memcpy(&new_app_info, &ota_write_data[sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t)], sizeof(esp_app_desc_t));
                    ESP_LOGI(TAG, "New firmware version: %s", new_app_info.version);

                    esp_app_desc_t running_app_info;
                    if (esp_ota_get_partition_description(running, &running_app_info) == ESP_OK) {
                        ESP_LOGI(TAG, "Running firmware version: %s", running_app_info.version);
                    }

                    const esp_partition_t* last_invalid_app = esp_ota_get_last_invalid_partition();
                    esp_app_desc_t invalid_app_info;
                    if (esp_ota_get_partition_description(last_invalid_app, &invalid_app_info) == ESP_OK) {
                        ESP_LOGI(TAG, "Last invalid firmware version: %s", invalid_app_info.version);
                    }

                    // check current version with last invalid partition
                    if (last_invalid_app != NULL) {
                        if (memcmp(invalid_app_info.version, new_app_info.version, sizeof(new_app_info.version)) == 0) {
                            ESP_LOGW(TAG, "New version is the same as invalid version.");
                            ESP_LOGW(TAG, "Previously, there was an attempt to launch the firmware with %s version, but it failed.", invalid_app_info.version);
                            ESP_LOGW(TAG, "The firmware has been rolled back to the previous version.");
                            fclose(firmware_file);
                            infinite_loop();
                        }
                    }

#ifndef CONFIG_EXAMPLE_SKIP_VERSION_CHECK
                    if (memcmp(new_app_info.version, running_app_info.version, sizeof(new_app_info.version)) == 0) {
                        ESP_LOGW(TAG, "Current running version is the same as a new. We will not continue the update.");
                        fclose(firmware_file);
                        infinite_loop();
                    }
#endif

                    image_header_was_checked = true;

                    err = esp_ota_begin(update_partition, OTA_WITH_SEQUENTIAL_WRITES, &update_handle);
                    if (err != ESP_OK) {
                        ESP_LOGE(TAG, "esp_ota_begin failed (%s)", esp_err_to_name(err));
                        fclose(firmware_file);
                        esp_ota_abort(update_handle);
                        task_fatal_error();
                    }
                    ESP_LOGI(TAG, "esp_ota_begin succeeded");
                } else {
                    ESP_LOGE(TAG, "received package is not fit len");
                    fclose(firmware_file);
                    esp_ota_abort(update_handle);
                    task_fatal_error();
                }
            }
            err = esp_ota_write(update_handle, (const void *)ota_write_data, data_read);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "esp_ota_write failed (%s)", esp_err_to_name(err));
                fclose(firmware_file);
                esp_ota_abort(update_handle);
                task_fatal_error();
            }
            binary_file_length += data_read;
            ESP_LOGD(TAG, "Written image length %d", binary_file_length);
        } else if (data_read == 0) {
            // 文件读取完毕
            if (feof(firmware_file)) {
                ESP_LOGI(TAG, "File reading completed");
                break;
            }
        }
    }
    
    // 关闭文件
    fclose(firmware_file);
    
    ESP_LOGI(TAG, "Total Write binary data length: %d", binary_file_length);
    
    if (binary_file_length == 0) {
        ESP_LOGE(TAG, "Error in receiving complete file");
        esp_ota_abort(update_handle);
        task_fatal_error();
    }
    
    err = esp_ota_end(update_handle);
    if (err != ESP_OK) {
        if (err == ESP_ERR_OTA_VALIDATE_FAILED) {
            ESP_LOGE(TAG, "Image validation failed, image is corrupted");
        } else {
            ESP_LOGE(TAG, "esp_ota_end failed (%s)!", esp_err_to_name(err));
        }
        task_fatal_error();
    }

    err = esp_ota_set_boot_partition(update_partition);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_set_boot_partition failed (%s)!", esp_err_to_name(err));
        task_fatal_error();
    }
    
    ESP_LOGI(TAG, "Prepare to restart system!");
    esp_restart();
    return;
}

/**
 * @brief 启动SD卡OTA升级
 * 
 * 从SD卡路径 /sdcard/OTA.bin 读取固件文件并进行OTA升级
 * 使用方法:
 * 1. 将编译好的 .bin 文件重命名为 OTA.bin
 * 2. 将文件复制到SD卡根目录
 * 3. 调用此函数启动升级
 * 4. 升级完成后系统自动重启
 */
void sd_ota_upgrade(void)
{
    ESP_LOGI(TAG, "Starting SD Card OTA upgrade");

    uint8_t sha_256[HASH_LEN] = { 0 };
    esp_partition_t partition;

    // get sha256 digest for the partition table
    partition.address   = ESP_PARTITION_TABLE_OFFSET;
    partition.size      = ESP_PARTITION_TABLE_MAX_LEN;
    partition.type      = ESP_PARTITION_TYPE_DATA;
    esp_partition_get_sha256(&partition, sha_256);
    print_sha256(sha_256, "SHA-256 for the partition table: ");

    // get sha256 digest for bootloader
    partition.address   = ESP_BOOTLOADER_OFFSET;
    partition.size      = ESP_PARTITION_TABLE_OFFSET;
    partition.type      = ESP_PARTITION_TYPE_APP;
    esp_partition_get_sha256(&partition, sha_256);
    print_sha256(sha_256, "SHA-256 for bootloader: ");

    // get sha256 digest for running partition
    esp_partition_get_sha256(esp_ota_get_running_partition(), sha_256);
    print_sha256(sha_256, "SHA-256 for current firmware: ");

    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t ota_state;
    if (esp_ota_get_state_partition(running, &ota_state) == ESP_OK) {
        switch (ota_state) {
            case ESP_OTA_IMG_NEW:
                ESP_LOGI(TAG, "OTA State: NEW - First boot after OTA update");
                break;
                
            case ESP_OTA_IMG_PENDING_VERIFY:
                ESP_LOGI(TAG, "OTA State: PENDING_VERIFY - Waiting for validation");
                bool diagnostic_is_ok = diagnostic();
                if (diagnostic_is_ok) {
                    ESP_LOGI(TAG, "Diagnostics completed successfully! Continuing execution ...");
                    esp_ota_mark_app_valid_cancel_rollback();
                } else {
                    ESP_LOGE(TAG, "Diagnostics failed! Start rollback to the previous version ...");
                    esp_ota_mark_app_invalid_rollback_and_reboot();
                }
                break;
                
            case ESP_OTA_IMG_VALID:
                ESP_LOGI(TAG, "OTA State: VALID - Application validated");
                break;
                
            case ESP_OTA_IMG_INVALID:
                ESP_LOGE(TAG, "OTA State: INVALID - Application marked as invalid");
                break;
                
            case ESP_OTA_IMG_ABORTED:
                ESP_LOGW(TAG, "OTA State: ABORTED - OTA update was aborted");
                break;
                
            case ESP_OTA_IMG_UNDEFINED:
                ESP_LOGW(TAG, "OTA State: UNDEFINED - State not set");
                break;
                
            default:
                ESP_LOGW(TAG, "OTA State: UNKNOWN (%d)", ota_state);
                break;
        }
    }

    // 创建SD卡OTA任务
    xTaskCreate(&sd_ota_task, "sd_ota_task", 8192, NULL, 5, NULL);
}

QueueHandle_t ota_tcp_t = NULL;

bool ota_tcp_enqueue_packet(uint32_t sequence, const uint8_t *data, size_t length)
{
    if (ota_tcp_t == NULL || (length > 0 && data == NULL) || length > 6144U) {
        return false;
    }
    ota_tcp_packet_t packet = { .sequence = sequence, .length = length, .data = NULL };
    if (length > 0) {
        packet.data = malloc(length);
        if (packet.data == NULL) return false;
        memcpy(packet.data, data, length);
    }
    if (xQueueSend(ota_tcp_t, &packet, pdMS_TO_TICKS(100)) != pdPASS) {
        free(packet.data);
        return false;
    }
    return true;
}

static void ota_tcp_drain_queue(void)
{
    if (ota_tcp_t == NULL) return;
    ota_tcp_packet_t packet;
    while (xQueueReceive(ota_tcp_t, &packet, 0) == pdPASS) {
        free(packet.data);
    }
}

//从tcp流式传输到sd卡
void ota_tcp_to_sd_task(void *arg){
    ESP_LOGI(TAG, "OTA TCP to SD task started");

    if (!sdcard_prepare_write_command()) {
        system_state_post(&(system_event_t){ .id = SYS_EVT_OTA_FAILED, .result = ESP_FAIL }, 0);
        vTaskDelete(NULL);
        return;
    }
    
    // 创建队列
    ota_tcp_t = xQueueCreate(10, sizeof(ota_tcp_packet_t));
    if (ota_tcp_t == NULL) {
        ESP_LOGE(TAG, "Failed to create OTA queue");
        system_state_post(&(system_event_t){ .id = SYS_EVT_OTA_FAILED, .result = ESP_ERR_NO_MEM }, 0);
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "OTA queue created");

    // 如果目标固件文件已存在，先删除再接收
    {
        struct stat st;
        if (stat(ota_write_path, &st) == 0) {
            ESP_LOGW(TAG, "Existing OTA file found, removing: %s", ota_write_path);
            if (remove(ota_write_path) != 0) {
                ESP_LOGE(TAG, "Failed to remove existing OTA file: %s, errno=%d (%s)",
                         ota_write_path, errno, strerror(errno));
                // 清理并退出任务
                if (ota_tcp_t) { ota_tcp_drain_queue(); QueueHandle_t q = ota_tcp_t; ota_tcp_t = NULL; vQueueDelete(q); }
                system_state_post(&(system_event_t){ .id = SYS_EVT_OTA_FAILED, .result = ESP_FAIL }, 0);
                vTaskDelete(NULL);
                return;
            }
        }
    }
    
    // 打开SD卡文件（追加模式）
    //const char *ota_sd_path = ota_write_path;
    FILE *ota_file = fopen(ota_write_path, "wb");
    if (ota_file == NULL) {
        ESP_LOGE(TAG, "Failed to open OTA file: %s", ota_write_path);
        ESP_LOGE(TAG, "Error: %s", strerror(errno));
        sdcard_report_write_failure(errno);
        ota_tcp_drain_queue();
        QueueHandle_t q = ota_tcp_t; ota_tcp_t = NULL; vQueueDelete(q);
        system_state_post(&(system_event_t){ .id = SYS_EVT_OTA_FAILED, .result = ESP_FAIL }, 0);
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "Opened OTA file: %s", ota_write_path);
    
    // 记录当前OTA包数目
    uint32_t ota_packet_num = 0;
    ota_tcp_packet_t received_packet = {0};
    uint32_t received_packet_num = 0;
    uint32_t total_bytes_written = 0;
    bool received_end = false;
    int retry_count = 0;
    const int max_retries = 5;  // 最大重试次数
    
    while(1){
        // 发送请求指令
        ESP_LOGI(TAG, "Requesting OTA packet #%lu", ota_packet_num);
        esp_send_to_edge(KEY_STA, CMD_OTA, ota_packet_num, END_EST);
        
        // 等待OTA包（带超时）
        if (xQueueReceive(ota_tcp_t, &received_packet, pdMS_TO_TICKS(5000)) == pdPASS) {
            received_packet_num = received_packet.sequence;
            ESP_LOGI(TAG, "Received packet notification: seq=%lu (expected=%lu)", 
                     received_packet_num, ota_packet_num);
            
            if (received_packet_num == ota_packet_num) {
                // 接收到了想要的包，将独立 payload 写入 SD 卡
                
                // 计算实际数据长度（假设存储在全局变量或通过其他方式获取）
                // 这里暂时假设每个包都是满的1024字节，最后一包可能不满
                // 实际应该从协议中获取真实长度
                size_t data_len = received_packet.length;
                
                // 写入SD卡
                errno = 0;
                size_t written = fwrite(received_packet.data, 1, data_len, ota_file);
                free(received_packet.data);
                received_packet.data = NULL;
                if (written != data_len) {
                    ESP_LOGE(TAG, "Failed to write OTA data to SD: expected %d, wrote %d", 
                             data_len, written);
                    ESP_LOGE(TAG, "Error: %s", strerror(errno));
                    sdcard_report_write_failure(errno);
                    retry_count = max_retries;
                    
                    if (retry_count >= max_retries) {
                        ESP_LOGE(TAG, "Max retries reached, aborting OTA");
                        break;
                    }
                    continue;  // 重试当前包
                } else {
                    total_bytes_written += written;
                    ESP_LOGI(TAG, "Written %d bytes to SD (seq=%lu, total=%lu bytes)", 
                             written, ota_packet_num, total_bytes_written);
                    
                    // 定期刷新文件
                    if (ota_packet_num % 50 == 0) {
                        if (fflush(ota_file) != 0 || fsync(fileno(ota_file)) != 0) {
                            sdcard_report_write_failure(errno);
                            retry_count = max_retries;
                            break;
                        }
                        ESP_LOGI(TAG, "SD file synced at packet %lu", ota_packet_num);
                    }
                    
                    // 重置重试计数
                    retry_count = 0;
                    
                    // 请求下一个包
                    ota_packet_num++;
                }
                
            } else if (received_packet_num < ota_packet_num) {
                // 收到旧包，忽略
                ESP_LOGW(TAG, "Received old packet seq=%lu, ignoring", received_packet_num);
                free(received_packet.data);
                received_packet.data = NULL;
                continue;
                
            } else if(received_packet_num > ota_packet_num && received_packet_num != 0xFFFFFFFF ){
                // 收到未来的包（可能丢包）
                ESP_LOGW(TAG, "Received future packet seq=%lu (expected=%lu), possible packet loss", 
                         received_packet_num, ota_packet_num);
                free(received_packet.data);
                received_packet.data = NULL;
                retry_count++;
                
                if (retry_count >= max_retries ) {
                    ESP_LOGE(TAG, "Max retries reached due to packet mismatch, aborting OTA");
                    break;
                }
            } else if( received_packet_num == 0xFFFFFFFF){
                ESP_LOGW(TAG, "Received END packet " );
                free(received_packet.data);
                received_packet.data = NULL;
                received_end = true;
                break;
            }
            
        } else {
            // 超时，没有接收到包
            ESP_LOGW(TAG, "Timeout waiting for OTA packet #%lu (retry %d/%d)", 
                     ota_packet_num, retry_count + 1, max_retries);
            retry_count++;
            
            if (retry_count >= max_retries) {
                ESP_LOGE(TAG, "Max retries reached (%d), aborting OTA task", max_retries);
                break;
            }
            
            // 继续重试（while循环会重新发送请求）
        }
        
        // 检查是否收到结束信号（例如服务器发送特殊包序号 0xFFFFFFFF）
        if (received_packet_num == 0xFFFFFFFF) {
            ESP_LOGI(TAG, "Received OTA end signal");
            break;
        }
    }
    
    // 清理资源
    ESP_LOGI(TAG, "OTA task finishing: total %lu packets, %lu bytes written", 
             ota_packet_num, total_bytes_written);
    
    if (ota_file) {
        if (fflush(ota_file) != 0 || fsync(fileno(ota_file)) != 0) {
            sdcard_report_write_failure(errno);
            received_end = false;
        }
        if (fclose(ota_file) != 0) {
            sdcard_report_write_failure(errno);
            received_end = false;
        }
        ESP_LOGI(TAG, "OTA file closed");
    }
    
    if (ota_tcp_t) {
        ota_tcp_drain_queue();
        QueueHandle_t q = ota_tcp_t; ota_tcp_t = NULL; vQueueDelete(q);
        ESP_LOGI(TAG, "OTA queue deleted");
    }
    
    // 检查是否成功完成
    if (!received_end || total_bytes_written == 0) {
        ESP_LOGE(TAG, "OTA task failed before a nonempty image was committed");
        // 删除不完整的文件
        remove(ota_write_path);  // 修复：使用 ota_write_path 而不是 ota_sd_path
        ESP_LOGI(TAG, "Removed incomplete OTA file");
        system_state_post(&(system_event_t){ .id = SYS_EVT_OTA_FAILED, .result = ESP_FAIL }, 0);
    } else {
        ESP_LOGI(TAG, "OTA task completed successfully");
        ESP_LOGI(TAG, "OTA firmware saved to: %s", ota_write_path);  // 修复：使用 ota_write_path
        // 可以在这里触发 SD 卡 OTA 升级
        // sd_ota_upgrade();
        system_state_post(&(system_event_t){ .id = SYS_EVT_OTA_FINISHED, .result = ESP_OK }, 0);
        esp_send_to_edge(KEY_STA, CMD_OTA, UINT32_MAX, END_EST);
    }
    
    ESP_LOGI(TAG, "OTA TCP to SD task exiting");
    vTaskDelete(NULL);
}

/**
 * @brief 读取当前运行固件的版本号并通过TCP发送
 * 
 * 发送格式: VER(3字节) + 版本号字符串(最多32字节) + EOV(3字节)
 * 使用 esp_ota_get_partition_description() 获取当前运行分区的固件信息
 */
void send_firmware_version(void)
{
    const char VER_header[3] = {'V', 'E', 'R'};
    const char EOV_ender[3] = {'E', 'O', 'V'};
    
    char version[32];
    if (device_info_get_firmware_version(version) == ESP_OK) {
        ESP_LOGI(TAG, "Current firmware version: %s", version);
        
        // 计算版本字符串长度
        size_t version_len = strlen(version);
        
        // 构建发送缓冲区: VER(3) + version + EOV(3)
        size_t total_len = 3 + version_len + 3;
        uint8_t *send_buffer = (uint8_t *)malloc(total_len);
        
        if (send_buffer == NULL) {
            ESP_LOGE(TAG, "Failed to allocate memory for version packet");
            return;
        }
        
        // 填充数据包
        memcpy(send_buffer, VER_header, 3);                      // 包头
        memcpy(send_buffer + 3, version, version_len);  // 版本号
        memcpy(send_buffer + 3 + version_len, EOV_ender, 3);     // 包尾
        
        // 发送到TCP队列
        add_to_tcp_queue(&tcp_outgoing_queue, send_buffer, total_len);
        
        ESP_LOGI(TAG, "Firmware version sent to TCP queue: %s (packet size: %d bytes)", 
                 version, total_len);
        
        // 释放缓冲区
        free(send_buffer);
        
    } else {
        ESP_LOGE(TAG, "Failed to get partition description");
    }
}
