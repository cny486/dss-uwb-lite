#ifndef _SD_CARD_H_
#define _SD_CARD_H_


#include <sys/unistd.h>
#include <stdio.h>
#include <inttypes.h>
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_chip_info.h"
#include "esp_system.h"

#include "esp_vfs_fat.h"
#include "driver/sdspi_host.h"
#include "driver/spi_common.h"
#include "sdmmc_cmd.h"
#include "driver/sdmmc_host.h"
#include "esp_vfs_fat.h"

#include "esp_mac.h"
#include <sys/stat.h>
#include <string.h>
#include "errno.h"
#include <dirent.h>
#include "constchar.h"
#include "dss_str.h"
#include "net_utils_ls.h"
#include "ads1220.h"
#include "control.h"

#define MOUNT_POINT "/sdcard"
#define PIN_NUM_CMD  2  
#define PIN_NUM_D0   3 
#define PIN_NUM_CLK  1
#define PIN_NUM_CS   12
#define EXAMPLE_MAX_CHAR_SIZE    64
#define MOUNT_POINT "/sdcard"


#define edge_rdy BIT0
#define recv_sus BIT1
#define recv_fail BIT2

/* Capacity below this threshold is not considered safe for a new recording
 * chunk.  It is deliberately larger than a single packet to avoid threshold
 * oscillation around FAT allocation boundaries. */
#define SD_RESERVE_BYTES (64U * 1024U)

/* SD upload is exposed as one logical byte stream made by concatenating the
 * regular files in /sdcard/data.  The application packet size is fixed so the
 * host only needs packet_count and total_bytes to validate the stream. */
#define SD_UPLOAD_PACKET_SIZE  (15U * 1024U)
#define SD_UPLOAD_MAX_FILES    64U
#define SD_UPLOAD_FRAME_MAGIC  0x5344U /* 'SD' */

typedef enum {
    SD_UPLOAD_IDLE = 0,
    SD_UPLOAD_WAIT_READY,
    SD_UPLOAD_SENDING,
    SD_UPLOAD_WAIT_MISSING,
    SD_UPLOAD_RETRANSMITTING,
    SD_UPLOAD_ABORTED,
    SD_UPLOAD_COMPLETE
} sd_upload_state_t;

typedef struct {
    uint32_t transfer_id;
    uint32_t packet_size;
    uint32_t packet_count;
    uint64_t total_bytes;
    uint32_t manifest_crc32;
} sd_upload_manifest_t;

typedef struct sd_write_t{
    char path[64];
    void *data_pointer;
    int len;
}sd_write_t; 

extern volatile bool sdcard_is_writing;

/* Sample-buffer ownership handshake.  A successfully enqueued buffer remains
 * owned by the SD writer until sdcard_wait_until_idle() observes no queued or
 * in-flight requests. */
bool sdcard_enqueue_sample_buffer(uint8_t *buffer);
bool sdcard_is_idle(void);
esp_err_t sdcard_wait_until_idle(TickType_t timeout);

bool sdcard_init(void);

/* Parse SD configuration into a caller-owned value.  It does not publish
 * runtime state; the caller submits it through system_state. */
esp_err_t sdcard_load_config(esp_dss_config_t *config);

esp_err_t sdcard_write_file(const char *path, void *data, int len);

void remove_all_file();

void sdcard_write_task(void *arg);

void sdcard_module_init();

esp_err_t update_all_file(void);
void remove_all_file();
void check_sd_info();
/* Read-only FAT capacity; does not enumerate files or change SD-full state. */
esp_err_t sdcard_get_capacity(uint64_t *total_bytes, uint64_t *used_bytes,
                              TickType_t timeout);
void update_sdcard_task(void *arg);
void sdcard_update_config();
/* Refreshes FAT capacity and clears a latched SD-full exception only after
 * sufficient space is available. */
bool sdcard_check_capacity_and_update_full_state(void);
/* Must be called before a command which creates or extends an SD file. */
bool sdcard_prepare_write_command(void);
/* Classifies a failed SD write/open/sync and latches SD_FULL when appropriate. */
void sdcard_report_write_failure(int write_errno);

// 遍历 /sdcard/data 下文件名并返回逗号分隔的时间段字符串（调用者需 free）
char *sd_list_time_segments(void);

void sdcard_reset_config();

/* Binary upload control frames received from the host.  The network task
 * forwards a complete SD upload frame here; SD access remains owned by the
 * upload task. */
bool sdcard_upload_handle_frame(const uint8_t *frame, size_t length);
sd_upload_state_t sdcard_upload_get_state(void);
bool sdcard_start_upload(void);

#endif

//这里写一点心得吧
//文件操作首先是以一个字符串为标志定位对应的文件，然后在文件中操作一个pointer来遍历每个内容
//这个内容的解码是怎么适配的呢
//通过flush和fsync这两个函数来深入理解写入的流程
