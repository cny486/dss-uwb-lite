#include "uwb.h"
#include "net_utils_ls.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>
#include "dss_str.h"
#include "system_state.h"
//这里可以使用不同的端口号进行tcp通信吗


static const char *TAG = "UWB";

/* UWB uses the main TCP reporting API when it needs to publish state.  The
 * former dedicated 54322 transport has been removed. */

// 初始化 UWB UART
static void uwb_uart_init(void) {
    uart_config_t uart_config = {
        .baud_rate = UWB_BAUD_RATE,
        .data_bits = UART_DATA_8_BITS,
        .parity    = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    
    // 安装驱动
    // RX 缓冲区设为 2048，TX 设为 0 (因为我们主要只读，写也是阻塞写)
    ESP_ERROR_CHECK(uart_driver_install(UWB_UART_NUM, UWB_BUF_SIZE * 2, 0, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_param_config(UWB_UART_NUM, &uart_config));
    ESP_ERROR_CHECK(uart_set_pin(UWB_UART_NUM, UWB_TX_PIN, UWB_RX_PIN, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
    
    ESP_LOGI(TAG, "UWB UART initialized on pins TX=%d, RX=%d, Baud=%d", UWB_TX_PIN, UWB_RX_PIN, UWB_BAUD_RATE);
}

void uwb_module_deinit(void) {
    ESP_LOGI(TAG, "Deinit UWB module");

    system_state_post(&(system_event_t){ .id = SYS_EVT_UWB_MODE_APPLIED, .arg0 = UWB_STATUS_DISABLED }, 0);

    /* Only the UART/DW1000 resources belong to this module. */
    uart_driver_delete(UWB_UART_NUM);
}

const char uwb_cmd_AT[] = "AT+MODE=0\r\n";
const char uwb_cmd_CJ[] = "AT+MODE=1\r\n";
const char uwb_cmd_master[] = "AT+ROLE=1\r\n"; 
const char uwb_cmd_slave[] = "AT+ROLE=0\r\n";

const char uwb_cmd_master_addr[] = "AT+MADDR=0000\r\n"; 
const char uwb_cmd_slave_addr0[] = "AT+SADDR0=0001\r\n"; 
const char uwb_cmd_slave_addr1[] = "AT+SADDR1=0002\r\n";
const char uwb_cmd_slave_addr2[] = "AT+SADDR2=0003\r\n";

const char uwb_cmd_slave_addr[] = "AT+MADDR0=0003\r\n"; 
const char uwb_cmd_slave_maddr[] = "AT+SADDR0=0000\r\n"; 

const char uwb_cmd_rst[] = "AT+RST\r\n";
const char uwb_cmd_all[] = "AT+ALL\r\n";
const char uwb_cmd_def[] = "AT+DEFT\r\n";

const char uwb_cmd_set_master[] = "AT+MODE=0\r\nAT+ROLE=1\r\nAT+MADDR=0000\r\nAT+SADDR0=0001\r\nAT+SADDR1=0002\r\nAT+SADDR2=0003\r\nAT+RST\r\nAT+MODE=1\r\n";
const char uwb_cmd_set_slave1[] = "AT+MODE=0\r\nAT+ROLE=0\r\nAT+MADDR=0001\r\nAT+SADDR0=0000\r\nAT+SADDR1=0002\r\nAT+SADDR2=0003\r\nAT+RST\r\nAT+MODE=1\r\n";

const char uwb_cmd_set_slave2[] = "AT+MODE=0\r\nAT+ROLE=0\r\nAT+MADDR=0002\r\nAT+SADDR0=0000\r\nAT+SADDR1=0002\r\nAT+SADDR2=0003\r\nAT+RST\r\nAT+MODE=1\r\n";

const char uwb_cmd_set_slave3[] = "AT+MODE=0\r\nAT+ROLE=0\r\nAT+MADDR=0003\r\nAT+SADDR0=0000\r\nAT+SADDR1=0002\r\nAT+SADDR2=0003\r\nAT+RST\r\nAT+MODE=1\r\n";

// 对外接口：向 UWB 串口写入指定字符串命令
// cmd: 要发送的字符串（以 \0 结尾）
// return: 实际写入的字节数，<0 表示失败
int uwb_send_cmd(const char *cmd)
{
    if (cmd == NULL) {
        return -1;
    }
    size_t len = strlen(cmd);
    if (len == 0) {
        return 0;
    }

    int written = uart_write_bytes(UWB_UART_NUM, cmd, len);
    if (written < 0) {
        ESP_LOGE(TAG, "UWB send cmd failed, err=%d", written);
    } else {
        ESP_LOGI(TAG, "UWB send cmd len=%d", written);
    }
    return written;
}
//设置uwb主机
void uwb_set_master(){
    //printf("set uwb master\n");
    uwb_send_cmd(uwb_cmd_AT);//设置为AT指令模式
    vTaskDelay(pdMS_TO_TICKS(100));
    uwb_read_and_print(20);//设定成功会返回OK
    uwb_send_cmd(uwb_cmd_master);//设置为主机
    vTaskDelay(pdMS_TO_TICKS(100));
    uwb_read_and_print(20);//设定成功会返回OK

    uwb_send_cmd(uwb_cmd_master_addr);//设置为主机
    vTaskDelay(pdMS_TO_TICKS(100));
    uwb_read_and_print(20);//设定成功会返回OK
    uwb_send_cmd(uwb_cmd_slave_addr0);//设置为主机
    vTaskDelay(pdMS_TO_TICKS(100));
    uwb_read_and_print(20);//设定成功会返回OK
    uwb_send_cmd(uwb_cmd_slave_addr1);//设置为主机
    vTaskDelay(pdMS_TO_TICKS(100));
    uwb_read_and_print(20);//设定成功会返回OK
    uwb_send_cmd(uwb_cmd_slave_addr2);//设置为主机
    vTaskDelay(pdMS_TO_TICKS(100));
    uwb_read_and_print(20);//设定成功会返回OK



    uwb_send_cmd(uwb_cmd_CJ);//进入测距模式
    vTaskDelay(pdMS_TO_TICKS(100));
    uwb_send_cmd(uwb_cmd_rst);//复位
    uwb_read_and_print(20);//设定成功会返回OK
}

void uwb_set_slave(){
    //printf("set uwb slave\n");
    uwb_send_cmd(uwb_cmd_AT);//设置为AT指令模式
    vTaskDelay(pdMS_TO_TICKS(100));
    uwb_read_and_print(20);//设定成功会返回OK
    uwb_send_cmd(uwb_cmd_slave);//设置为从机
    vTaskDelay(pdMS_TO_TICKS(100));
    uwb_read_and_print(20);//设定成功会返回OK

    uwb_send_cmd(uwb_cmd_slave_addr);//设置为主机
    vTaskDelay(pdMS_TO_TICKS(100));
    uwb_read_and_print(20);//设定成功会返回OK
    uwb_send_cmd(uwb_cmd_slave_maddr);//设置为主机
    vTaskDelay(pdMS_TO_TICKS(100));
    uwb_read_and_print(20);//设定成功会返回OK


    uwb_send_cmd(uwb_cmd_CJ);//进入测距模式
    vTaskDelay(pdMS_TO_TICKS(100));
    uwb_send_cmd(uwb_cmd_rst);//复位
    uwb_read_and_print(20);//设定成功会返回OK
}

void uwb_all_config(){
    //printf("set uwb slave\n");
    uwb_send_cmd(uwb_cmd_all);//获取所有设置
    vTaskDelay(pdMS_TO_TICKS(100));
    uwb_read_and_print(20);//设定成功会返回OK
   
}



// 简单调试函数：从 UWB UART 读取一次数据并打印出来
// timeout_ms: 读取超时时间（毫秒）
// 返回值：实际读取的字节数，<0 表示出错
int uwb_read_and_print(int timeout_ms)
{
    uint8_t buf[64];
    int len = uart_read_bytes(UWB_UART_NUM, buf, sizeof(buf), pdMS_TO_TICKS(timeout_ms));
    if (len < 0) {
        ESP_LOGE(TAG, "UWB read failed, err=%d", len);
        return len;
    }
    if (len == 0) {
        ESP_LOGI(TAG, "UWB read timeout, no data");
        return 0;
    }

    ESP_LOGI(TAG, "UWB read %d bytes", len);

    // 以十六进制打印
    printf("UWB HEX: ");
    for (int i = 0; i < len; ++i) {
        printf("%02X ", buf[i]);
    }
    printf("\r\n");

    // 如果数据是可打印 ASCII，也顺便按字符串形式打印一遍
    int printable = 1;
    for (int i = 0; i < len; ++i) {
        if (buf[i] < 0x20 || buf[i] > 0x7E) { // 非可见字符
            printable = 0;
            break;
        }
    }
    if (printable) {
        char s[UWB_BUF_SIZE + 1];
        int copy_len = len > UWB_BUF_SIZE ? UWB_BUF_SIZE : len;
        memcpy(s, buf, copy_len);
        s[copy_len] = '\0';
        ESP_LOGI(TAG, "UWB ASCII: %s", s);
    }

    return len;
}

// 将给定字符串按 "\r\n" 结尾分割为多条命令，并逐条发送
// buf: 包含多条命令的字符串，可以是以 "\r\n" 分隔的长串
// 示例："AT+MODE=0\r\nAT+ROLE=1\r\n"
// 返回值：成功发送的命令条数
int uwb_send_multi_cmd(const char *buf)
{
    if (buf == NULL) {
        return 0;
    }

    int count = 0;
    const char *p = buf;

    while (*p != '\0') {
        const char *line_start = p;
        const char *cr = NULL;

        // 查找 "\r\n" 作为一条命令的结束
        while (*p != '\0') {
            if (*p == '\r' && *(p + 1) == '\n') {
                cr = p;
                p += 2;  // 跳过 "\r\n"
                break;
            }
            p++;
        }

        // 没有找到结尾，退出
        if (cr == NULL) {
            break;
        }

        size_t cmd_len = (size_t)(cr - line_start + 2); // 包括 "\r\n"
        if (cmd_len > 2) { // 至少要有内容+结尾
            char tmp[128];
            if (cmd_len >= sizeof(tmp)) {
                cmd_len = sizeof(tmp) - 1;
            }
            memcpy(tmp, line_start, cmd_len);
            tmp[cmd_len] = '\0';

            uwb_send_cmd(tmp);
            count++;
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }

    return count;
}

// 模块初始化入口
void uwb_module_init(void) {
    uwb_uart_init();
    //uwb_set_master();
    //uwb_send_cmd(uwb_cmd_def);
    //vTaskDelay(pdMS_TO_TICKS(500));
    //uwb_read_and_print(20);
    //uwb_set_slave();
    //判断是否有uwb设备
    //uwb_send_cmd(uwb_cmd_AT);
    //vTaskDelay(pdMS_TO_TICKS(500));
    //uwb_read_and_print(20);
    if(1){
        printf("there is a uwb,init uwb task!");
        system_state_post(&(system_event_t){ .id = SYS_EVT_UWB_MODE_APPLIED, .arg0 = UWB_STATUS_IDLE }, 0);
        //uwb_send_multi_cmd(uwb_cmd_set_slave2);
        //vTaskDelay(pdMS_TO_TICKS(500));
        //uwb_read_and_print(20);
    }else{
        printf("there is no uwb,deinit uwb!");
        system_state_post(&(system_event_t){ .id = SYS_EVT_UWB_MODE_APPLIED, .arg0 = UWB_STATUS_DISABLED }, 0);
        uwb_module_deinit();

    }
    

}


