/*
 * SPDX-FileCopyrightText: 2010-2022 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

#include <stdio.h>
#include <inttypes.h>
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_system.h"
#include "esp_log.h"
#include "net_utils_ls.h"
#include "tpl0401a.h"
#include "driver/i2c_master.h"
#include "dss_str.h"
#include "system_state.h"
#include "ads1220.h"

static const char *TAG = "TPL0401A";

// 新驱动的句柄
static i2c_master_bus_handle_t s_i2c_bus_handle = NULL;
static i2c_master_dev_handle_t s_tpl0401a_dev_handle = NULL;
static i2c_master_dev_handle_t offset_dev_handle = NULL;    //偏移
static i2c_master_dev_handle_t gain_dev_handle = NULL;      //增益
static i2c_master_dev_handle_t tpl1401_gain_dev_handle = NULL;  //TPL1401 控制用电位计
static i2c_master_dev_handle_t tpl1401_offset_dev_handle = NULL;  //TPL1401 控制用电位计

uint8_t tpl1401_gain_position_current = 128;
uint8_t tpl1401_offset_position_current = 128;


// 初始化，使用新的 I2C NG 驱动
// 在这里增加初始化的 数字电位计
esp_err_t tpl0401a_init(void){
    esp_err_t ret;
    
    // 配置 I2C 总线参数
    i2c_master_bus_config_t bus_config = {
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .i2c_port = I2C_MASTER_NUM,
        .scl_io_num = I2C_MASTER_SCL,
        .sda_io_num = I2C_MASTER_SDA,
        .glitch_ignore_cnt = 0,
        .flags.enable_internal_pullup = true,
    };
    
    // 创建 I2C 总线（如果已存在会返回错误，可以忽略）
    ret = i2c_new_master_bus(&bus_config, &s_i2c_bus_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "I2C 总线创建失败: %s", esp_err_to_name(ret));
        return ret;
    }
    
    // 配置 TPL0401A 设备参数
    i2c_device_config_t dev_config = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = TPL0401B_ADDR, // [修正] Offset 使用 A 地址
        .scl_speed_hz = I2C_MASTER_FREQ,
    };
    
    // 将 TPL0401A 设备添加到总线
    ret = i2c_master_bus_add_device(s_i2c_bus_handle, &dev_config, &offset_dev_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "I2C 设备添加失败: %s", esp_err_to_name(ret));
        // 清理总线
        i2c_del_master_bus(s_i2c_bus_handle);
        s_i2c_bus_handle = NULL;
        return ret;
    }
    
    ESP_LOGI(TAG, "offset (TPL0401A) 初始化成功");

    i2c_device_config_t dev1_config = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = TPL0401A_ADDR, // [修正] Gain 使用 B 地址
        .scl_speed_hz = I2C_MASTER_FREQ,
    };
    
    // 将 TPL0401A 设备添加到总线
    ret = i2c_master_bus_add_device(s_i2c_bus_handle, &dev1_config, &gain_dev_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "I2C 设备添加失败: %s", esp_err_to_name(ret));
        // 清理总线
        i2c_del_master_bus(s_i2c_bus_handle);
        s_i2c_bus_handle = NULL;
        return ret;
    }

    ESP_LOGI(TAG, "gain (TPL0401B) 初始化成功");
     //================= TPL1401 初始化 =================//
     i2c_device_config_t dev1401_config_1 = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = TPL1401_GAIN_ADDR,
        .scl_speed_hz = I2C_MASTER_FREQ,
    };

    ret = i2c_master_bus_add_device(s_i2c_bus_handle, &dev1401_config_1, &tpl1401_gain_dev_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "TPL1401 设备添加失败: %s", esp_err_to_name(ret));
        i2c_del_master_bus(s_i2c_bus_handle);
        s_i2c_bus_handle = NULL;
        return ret;
    }
    ESP_LOGI(TAG, "gain (TPL1401) 初始化成功");

     //================= TPL1401 初始化 =================//
     i2c_device_config_t dev1401_config = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = TPL1401_OFFSET_ADDR,
        .scl_speed_hz = I2C_MASTER_FREQ,
    };

    ret = i2c_master_bus_add_device(s_i2c_bus_handle, &dev1401_config, &tpl1401_offset_dev_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "TPL1401 设备添加失败: %s", esp_err_to_name(ret));
        i2c_del_master_bus(s_i2c_bus_handle);
        s_i2c_bus_handle = NULL;
        return ret;
    }
    ESP_LOGI(TAG, "offset (TPL1401) 初始化成功");

    return ESP_OK;
}

// 通过 I2C 通信修改阻值（使用新驱动）
esp_err_t offset_change_resistance(uint8_t value){
    esp_err_t ret;
    
    // 检查设备是否已初始化
    if (offset_dev_handle == NULL) {
        ESP_LOGE(TAG, "设备未初始化，请先调用 tpl0401a_init()");
        return ESP_ERR_INVALID_STATE;
    }
    
    // 限制范围为 16-127
    uint8_t code = value;
    if (code > 127) {
        code = 127;
    }

    uint8_t write_buf[2] = {TPL0401B_REG_WIPER, code};
    
    // 使用新驱动的 transmit API 直接发送数据
    ret = i2c_master_transmit(offset_dev_handle , write_buf, sizeof(write_buf), I2C_MASTER_TIMEOUT);
    
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "设置电阻值失败: %s", esp_err_to_name(ret));
        esp_send_to_edge(KEY_ERR,CMD_GAIN,0,END_EST);
        return ret;
    }

    system_state_set_tpl0401_offset_wiper(code);
    //ESP_LOGI(TAG, "电阻值设置为: %u/128", code);
    return ESP_OK;
}

esp_err_t gain_change_resistance(uint8_t value){
    esp_err_t ret;

    /* Any gain adjustment invalidates a previously established offset. */
    ads1220_calibration_invalidate();
    
    // 检查设备是否已初始化
    if (gain_dev_handle == NULL) {
        ESP_LOGE(TAG, "设备未初始化，请先调用 tpl0401a_init()");
        return ESP_ERR_INVALID_STATE;
    }
    
    // 限制范围为 16-127
    uint8_t code = value;
    if (code < 16) {
        code = 16;
    } else if (code > 127) {
        code = 127;
    }

    uint8_t write_buf[2] = {TPL0401A_REG_WIPER, code};
    
    // 使用新驱动的 transmit API 直接发送数据
    ret = i2c_master_transmit(gain_dev_handle , write_buf, sizeof(write_buf), I2C_MASTER_TIMEOUT);
    
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "设置电阻值失败: %s", esp_err_to_name(ret));
        esp_send_to_edge(KEY_ERR,CMD_GAIN,0,END_EST);
        return ret;
    }
    
    //ESP_LOGI(TAG, "电阻值设置为: %u/128", code);
    return ESP_OK;
}

esp_err_t tpl1401_set_gain_position(uint8_t value)
{
    if (value > 255) value = 255;  // 限定范围
    // 1️⃣ 先确保芯片 Power Up（清 DPOT_PDN 位 = 00）
    uint16_t general_cfg = 0x01E0;//0x01F0 & ~(0x18); // 原值 & ~(bit4+bit3) → DPOT_PDN=00
    uint8_t cfg_buf[3] = {
        0xD1,                  // GENERAL_CONFIG 寄存器地址
        (general_cfg >> 8) & 0xFF, // MSB
        general_cfg & 0xFF         // LSB
    };
    i2c_master_transmit(tpl1401_gain_dev_handle, cfg_buf, sizeof(cfg_buf), I2C_MASTER_TIMEOUT);
    

    uint16_t reg_value = ((uint16_t)value) << 4; // 左对齐到寄存器

    uint8_t write_buf[3];
    write_buf[0] = 0x21;               // DPOT_POSITION 寄存器地址
    write_buf[1] = (reg_value >> 8) & 0xFF;  // MSB
    write_buf[2] = reg_value & 0xFF;         // LSB

    esp_err_t ret = i2c_master_transmit(
        tpl1401_gain_dev_handle,
        write_buf,
        sizeof(write_buf),
        I2C_MASTER_TIMEOUT
    );

    if (ret != ESP_OK) {
        ESP_LOGE("TPL1401", "写电位器失败: %s", esp_err_to_name(ret));
        return ret;
    }

    tpl1401_gain_position_current = value;
    ESP_LOGI("TPL1401", "电位器写入档位: %d", value);
    return ESP_OK;
}


esp_err_t tpl1401_set_offset_position(uint8_t value)
{
    if (value > 255) value = 255;  // 限定范围
    // 1️⃣ 先确保芯片 Power Up（清 DPOT_PDN 位 = 00）
    uint16_t general_cfg = 0x01E0;//0x01F0 & ~(0x18); // 原值 & ~(bit4+bit3) → DPOT_PDN=00
    uint8_t cfg_buf[3] = {
        0xD1,                  // GENERAL_CONFIG 寄存器地址
        (general_cfg >> 8) & 0xFF, // MSB
        general_cfg & 0xFF         // LSB
    };
    i2c_master_transmit(tpl1401_offset_dev_handle, cfg_buf, sizeof(cfg_buf), I2C_MASTER_TIMEOUT);
    

    uint16_t reg_value = ((uint16_t)value) << 4; // 左对齐到寄存器

    uint8_t write_buf[3];
    write_buf[0] = 0x21;               // DPOT_POSITION 寄存器地址
    write_buf[1] = (reg_value >> 8) & 0xFF;  // MSB
    write_buf[2] = reg_value & 0xFF;         // LSB

    esp_err_t ret = i2c_master_transmit(
        tpl1401_offset_dev_handle,
        write_buf,
        sizeof(write_buf),
        I2C_MASTER_TIMEOUT
    );

    if (ret != ESP_OK) {
        ESP_LOGE("TPL1401", "写电位器失败: %s", esp_err_to_name(ret));
        return ret;
    }

    tpl1401_offset_position_current = value;
    system_state_set_tpl1401_offset_position(value);
    ESP_LOGI("TPL1401", "电位器写入档位: %d", value);
    return ESP_OK;
}

