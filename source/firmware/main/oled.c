//主要是调用ssd1306的函数，用于做一个基础的显示，后续可以维护一个显示任务（GUI）
#include "oled.h"

static char *TAG = "OLED";

//-----------------//
//-----全局变量-----//
//-----------------//
SSD1306_t dev;          //屏幕控制结构体

//-----------------//
//-----外部变量-----//
//-----------------//
extern esp_dss_t dss;

//-----------------//
//-----功能函数-----//
//-----------------//
//初始化，判断屏幕是否存在，打印一行基础信息
bool oled_ssd1306_init(){
    
    i2c_master_init(&dev, PIN_NUM_SDA , PIN_NUM_SCL , PIN_NUM_RST);

    if (i2c_master_probe(dev._i2c_bus_handle, I2C_HW_ADDR, pdMS_TO_TICKS(1000)) != ESP_OK){

        ESP_LOGI(TAG, "Deinitialize I2C bus\n");
        i2c_del_master_bus(dev._i2c_bus_handle);

        return 0;
    }else{
    i2c_init(&dev, 128, 64); // 宽128，高64或32，根据你的屏幕修改
    ssd1306_clear_screen(&dev, false);
    ssd1306_display_text(&dev, 0, "Hello, ESP32!", 14, false);

    return 1;
    }
}

//显示当前设备状态
void show_init_info(){
    ssd1306_clear_screen(&dev, false);

    if(dss.sd == 1){
        ssd1306_display_text(&dev, 1, "sd:1", 5, false);
    }else{
        ssd1306_display_text(&dev, 1, "sd:0", 5, false);
    }

}

//打印当前屏幕结构体信息
void ssd1306_print_dev_info(SSD1306_t *dev) {
    if (dev == NULL) {
        ESP_LOGE("SSD1306_DEBUG", "dev pointer is NULL");
        return;
    }

    // 串口打印详细信息
    ESP_LOGI("SSD1306_DEBUG", "===== SSD1306 Device Info =====");
    ESP_LOGI("SSD1306_DEBUG", "Address: 0x%02X", dev->_address);
    ESP_LOGI("SSD1306_DEBUG", "Width: %d", dev->_width);
    ESP_LOGI("SSD1306_DEBUG", "Height: %d", dev->_height);
    ESP_LOGI("SSD1306_DEBUG", "Pages: %d", dev->_pages);
    ESP_LOGI("SSD1306_DEBUG", "Flip: %s", dev->_flip ? "true" : "false");
    ESP_LOGI("SSD1306_DEBUG", "I2C Num: %d", dev->_i2c_num);
    ESP_LOGI("SSD1306_DEBUG", "scEnable: %s", dev->_scEnable ? "true" : "false");
    ESP_LOGI("SSD1306_DEBUG", "scStart: %d", dev->_scStart);
    ESP_LOGI("SSD1306_DEBUG", "scEnd: %d", dev->_scEnd);
    ESP_LOGI("SSD1306_DEBUG", "scDirection: %d", dev->_scDirection);
    ESP_LOGI("SSD1306_DEBUG", "spi_device_handle: %p", dev->_spi_device_handle);
    ESP_LOGI("SSD1306_DEBUG", "i2c_bus_handle: %p", dev->_i2c_bus_handle);
    ESP_LOGI("SSD1306_DEBUG", "i2c_dev_handle: %p", dev->_i2c_dev_handle);
    ESP_LOGI("SSD1306_DEBUG", "==============================");

    
}

void oled_module_init(){
    
    if(oled_ssd1306_init() == 0){
        printf("there is no oled\n");
        dss.oled = 0;
    }else{
        printf("oled init sucess!\n");
        dss.oled = 1;
    };
       
}