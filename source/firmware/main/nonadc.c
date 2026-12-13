//这里是写一个假数据
//分配一块内存
//数据

#include "nonadc.h"
#include "net_utils_ls.h"
int fak_sps = 2000;
uint8_t *fake_buffer_1;
uint8_t *fake_buffer_2;
extern int64_t time_offset;
extern TCP_data_queue *tcp_outgoing_queue;  //
uint32_t dts = 2*2000 + 59;
extern uint8_t UUID[32]; 



void init_2_buffer(){
    size_t size = 2000 * 2 + 59;  // 4059 字节

    fake_buffer_1 = (uint8_t *)malloc(size);
    fake_buffer_2 = (uint8_t *)malloc(size);

    if (fake_buffer_1 == NULL || fake_buffer_2 == NULL) {
        printf("Memory allocation failed!\n");
        free(fake_buffer_1);
        free(fake_buffer_2);
        fake_buffer_1 = NULL;
        fake_buffer_2 = NULL;
    } else {
        printf("Allocated two buffers of %zu bytes each\n", size);

        
    }

}
void fill_buffer(){
    
    uint32_t packet_time = 1000;//ms
    uint8_t float_num = 16;
    uint32_t trriger_times = 2000;
    //uint32_t dts = 2*2000 + 59;
    //check_hour(d_time_stamp_t);//检查是否跨秒

    packet_time = 1000;//2000cn = 0.1s = 1000ms

    //uint8_t float_num;

    //printf();

    //uint16_t triggered_times_t = cn;//这里暂时给一个固定值

    //数据头操作(0-2)
    fake_buffer_1[0] = (uint8_t)DATA_header[0]; 
    fake_buffer_1[1] = (uint8_t)DATA_header[1]; 
    fake_buffer_1[2] = (uint8_t)DATA_header[2]; 

    //UUID(3-34)
    memcpy(&fake_buffer_1[3], &UUID, 32);
    //totalsize(35-38)
    memcpy(&fake_buffer_1[35], &dts, 4);
    //time_stamp(39-46)
    //memcpy(&fake_buffer_1[39], &d_time_stamp_t, 8);
    //packet_time(47-50)
    memcpy(&fake_buffer_1[47], &packet_time, 4);
    //trriger_times(51-54)
    memcpy(&fake_buffer_1[51], &trriger_times, 4);//待会儿改成uint32_t
    //float_num(55)
    fake_buffer_1[55] = float_num;

    int payload_len = dts - 56 - 3; // 可填充长度
    int sine_len = 64;              // 查找表长度（1 个周期点数）
    uint8_t sine_table[64];

    // 生成正弦波表 (0~255)
    for (int i = 0; i < sine_len; i++) {
        sine_table[i] = (uint8_t)(127.5 * (1 + sin(2 * PI * i / sine_len)));
    }

    // 拷贝正弦波循环填充
    for (int i = 0; i < payload_len; i++) {
        fake_buffer_1[56 + i] = sine_table[i % sine_len];
    }

    //eof
    memcpy(&fake_buffer_1[dts - 3], &EOF_ender, 3); // copy the end of message to the end of the data


}

void send_fake_info_task(void *arg){
    uint64_t d_time_stamp_t;
    uint64_t data_time_stamp;
    while(1){
    data_time_stamp = esp_timer_get_time();
    d_time_stamp_t =  data_time_stamp + time_offset;
    memcpy(&fake_buffer_1[39], &d_time_stamp_t, 8);
    add_to_tcp_queue(&tcp_outgoing_queue, fake_buffer_1, dts);
    vTaskDelay(200);

    }

}