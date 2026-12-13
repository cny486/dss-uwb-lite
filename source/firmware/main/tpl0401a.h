#ifndef TPL0401A_H
#define TPL0401A_H

#include "esp_err.h"
#include "driver/i2c_master.h"

// TPL0401A I2C地址 (7位地址)
#define TPL0401A_ADDR           0x2E
#define TPL0401B_ADDR           0x3E    // 数字电位计B
#define TPL1401_GAIN_ADDR            0x48    // 数字电位计1401 用于控制
#define TPL1401_OFFSET_ADDR        0x49    //

// I2C配置参数
#define I2C_MASTER_SCL       41      // GPIO号，用于I2C主机时钟
#define I2C_MASTER_SDA       42      // GPIO号，用于I2C主机数据
#define I2C_MASTER_NUM          I2C_NUM_0   // I2C端口号
#define I2C_MASTER_FREQ     4000  // I2C主机时钟频率
#define I2C_MASTER_TIMEOUT   1000

// TPL0401A寄存器地址
#define TPL0401A_REG_WIPER      0x00    // 数字电位计A
#define TPL0401B_REG_WIPER      0x00    // 数字电位计B

// 函数声明
esp_err_t tpl0401a_init(void);
esp_err_t offset_change_resistance(uint8_t value);
esp_err_t gain_change_resistance(uint8_t value);
// 新增：TPL1401 256 档位阻值设置
esp_err_t tpl1401_change_resistance(uint8_t value);
esp_err_t tpl0401a_deinit(void);  // 新增：清理资源
esp_err_t tpl1401_read_reg(uint8_t reg, uint16_t *value);
void tpl1401_dump_registers(void);
extern uint8_t tpl1401_gain_position_current;
extern uint8_t tpl1401_offset_position_current;
esp_err_t tpl1401_set_gain_position(uint8_t value);
esp_err_t tpl1401_set_offset_position(uint8_t value);
esp_err_t tpl1401_power_up(void);

#endif // TPL0401A_H
