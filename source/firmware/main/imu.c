#include "imu.h"
#include <stdio.h>
#include <string.h>
#include "driver/i2c_master.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "tcp_protocol.h"
#include "net_utils_ls.h"

extern TCP_data_queue *tcp_outgoing_queue;

typedef struct {
    uint64_t hz;
    uint32_t epoch;
} imu_command_t;

enum { IMU_OK, IMU_INVALID, IMU_IO, IMU_RESOURCE };
enum { REG_DIV = 0x19, REG_ACCEL = 0x3b, REG_POWER = 0x6b, REG_ID = 0x75 };
static QueueHandle_t commands;
static TaskHandle_t worker;
static esp_timer_handle_t timer;
static i2c_master_bus_handle_t bus;
static i2c_master_dev_handle_t device;
static uint32_t epoch, sequence;
static uint16_t rate;
static int64_t origin_us;
static uint64_t slot;
enum { IMU_MAX_HZ = 2000, IMU_BATCH_HZ = 250, IMU_MAX_READ_ERRORS = 3 };
static uint8_t batch[((IMU_MAX_HZ + IMU_BATCH_HZ - 1) / IMU_BATCH_HZ) * 33];
static unsigned read_errors;
static size_t used;

static void flush_samples(void)
{
    if (used) tcp_queue_session_frame(batch, used, epoch);
    used = 0;
}

static bool connected(uint32_t expected)
{
    return tcp_module_is_connected() && expected == tcp_protocol_connection_epoch();
}

static void respond(uint8_t status, uint16_t hz, uint32_t session)
{
    uint8_t reply[] = {'I','M','U','S',status,hz >> 8,hz & 255,'E','O','F'};
    for (unsigned attempt = 0; attempt < 4 && connected(session); ++attempt) {
        if (tcp_queue_session_frame(reply, sizeof(reply), session)) return;
        if (attempt < 3) vTaskDelay(1);
    }
}

static esp_err_t read_regs(uint8_t reg, uint8_t *data, size_t count)
{
    return i2c_master_transmit_receive(device, &reg, 1, data, count, 30);
}

static esp_err_t power(uint8_t value)
{
    const uint8_t cmd[] = {REG_POWER, value};
    return i2c_master_transmit(device, cmd, sizeof(cmd), 30);
}

static void stop(void)
{
    if (rate) esp_timer_stop(timer);
    used = 0;
    rate = 0;
    if (device) {
        power(0x40); // SLEEP
        i2c_master_bus_rm_device(device);
        device = NULL;
    }
    if (bus) {
        i2c_del_master_bus(bus);
        bus = NULL;
    }
}

static uint8_t start_sensor(uint16_t hz)
{
    const i2c_master_bus_config_t cfg = {
        .i2c_port = I2C_NUM_1, .sda_io_num = GPIO_NUM_17, .scl_io_num = GPIO_NUM_18,
        .clk_source = I2C_CLK_SRC_DEFAULT, .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    if (i2c_new_master_bus(&cfg, &bus) != ESP_OK) return IMU_RESOURCE;
    for (unsigned addr = 0x68; addr <= 0x69; ++addr) {
        esp_err_t probe = i2c_master_probe(bus, addr, 30);
        if (probe != ESP_OK) {
            printf("IMU probe 0x%02x: %s\n", addr, esp_err_to_name(probe));
            continue;
        }
        const i2c_device_config_t dev = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = addr, .scl_speed_hz = hz > 200 ? 400000 : 100000,
        };
        if (i2c_master_bus_add_device(bus, &dev, &device) != ESP_OK) return IMU_RESOURCE;
        uint8_t id = 0;
        esp_err_t rc = read_regs(REG_ID, &id, 1);
        printf("IMU 0x%02x WHO_AM_I=0x%02x %s\n", addr, id, esp_err_to_name(rc));
        // Module revisions can change WHO_AM_I. Verify configuration below.
        if (rc == ESP_OK) break;
        i2c_master_bus_rm_device(device);
        device = NULL;
    }
    if (!device || power(0x80) != ESP_OK) return IMU_IO;
    vTaskDelay(pdMS_TO_TICKS(110));
    if (power(1) != ESP_OK) return IMU_IO; // PLL X gyro
    vTaskDelay(pdMS_TO_TICKS(50));
    // MPU6050: only write 0x19..0x1c. DLPF=0 enables 8 kHz gyro
    // updates, but acceleration remains at 1 kHz even in this mode.
    const uint8_t setup[] = {REG_DIV, 0, hz > 1000 ? 0 : 3, 0x10, 0x10};
    const size_t n = sizeof(setup) - 1;
    uint8_t check[4];
    if (i2c_master_transmit(device, setup, n + 1, 30) != ESP_OK ||
        read_regs(REG_DIV, check, n) != ESP_OK ||
        memcmp(check, setup + 1, n)) return IMU_IO;
    return IMU_OK;
}

static void tick(void *arg)
{
    xTaskNotify((TaskHandle_t)arg, 1, eSetBits);
}

static void configure(imu_command_t cmd)
{
    if (!connected(cmd.epoch)) return;
    if (epoch != cmd.epoch) stop();
    epoch = cmd.epoch;
    if (cmd.hz > IMU_MAX_HZ) { respond(IMU_INVALID, rate, epoch); return; }
    if (rate) flush_samples();
    // Repeated requests must not postpone the next sample (especially at 1 Hz).
    if (rate && rate == cmd.hz) { respond(IMU_OK, rate, epoch); return; }
    if (!cmd.hz) { stop(); respond(IMU_OK, 0, epoch); return; }
    if (!timer) {
        const esp_timer_create_args_t args = {
            .callback = tick, .arg = xTaskGetCurrentTaskHandle(), .name = "imu",
            .skip_unhandled_events = true,
        };
        if (esp_timer_create(&args, &timer) != ESP_OK) {
            respond(IMU_RESOURCE, 0, epoch);
            return;
        }
    }
    if (rate && ((rate > 200) != (cmd.hz > 200) ||
                 (rate > 1000) != (cmd.hz > 1000))) stop();
    if (rate) {
        esp_timer_stop(timer);
        rate = 0;
    } else {
        uint8_t status = start_sensor((uint16_t)cmd.hz);
        if (status != IMU_OK || !connected(epoch)) {
            stop();
            respond(status, 0, epoch);
            return;
        }
        sequence = 0;
        read_errors = 0;
    }
    origin_us = esp_timer_get_time();
    slot = 1;
    if (esp_timer_start_periodic(timer, (1000000U + cmd.hz / 2) / cmd.hz) != ESP_OK) {
        stop();
        respond(IMU_RESOURCE, 0, epoch);
        return;
    }
    rate = cmd.hz;
    respond(IMU_OK, rate, epoch);
}

static void sample(void)
{
    // A delayed worker can coalesce ticks. Count skipped periods, never replay them.
    const int64_t now = esp_timer_get_time();
    const uint32_t period = (1000000U + rate / 2) / rate;
    const uint64_t due = (now - origin_us + period / 2) / period;
    if (due < slot) return;
    sequence += (uint32_t)(due - slot);
    slot = due + 1;
    uint8_t data[14];
    if (read_regs(REG_ACCEL, data, sizeof(data)) != ESP_OK) {
        // Skip a failed slot rather than reusing data or stopping on one NACK.
        ++sequence;
        flush_samples();
        if (++read_errors >= IMU_MAX_READ_ERRORS) {
            stop();
            respond(IMU_IO, 0, epoch);
        }
        return;
    }
    read_errors = 0;
    uint64_t us = esp_timer_get_time();
    uint8_t frame[33] = {'I','M','U','D'};
    for (unsigned i = 0; i < 4; ++i) frame[7-i] = sequence >> (8*i);
    for (unsigned i = 0; i < 8; ++i) frame[15-i] = us >> (8*i);
    memcpy(frame + 16, data, 6);
    memcpy(frame + 22, data + 8, 6);
    // MPU6050 temperature in signed centi-degrees, independent of ID.
    const int32_t raw = (int16_t)((data[6] << 8) | data[7]);
    const uint16_t temp = (uint16_t)(3653 + raw * 100 / 340);
    frame[28] = temp >> 8;
    frame[29] = temp & 255;
    memcpy(frame + 30, "EOF", 3);
    ++sequence; // A full TX queue produces a visible gap, never a blocking retry.
    if (!connected(epoch)) return;
    memcpy(batch + used, frame, sizeof(frame));
    used += sizeof(frame);
    // At most eight samples per queue entry; keep low rates immediate.
    if (used >= sizeof(frame) * ((rate + IMU_BATCH_HZ - 1U) / IMU_BATCH_HZ)) flush_samples();
}

static void imu_task(void *arg)
{
    for (;;) {
        uint32_t events;
        xTaskNotifyWait(0, UINT32_MAX, &events, portMAX_DELAY);
        if (rate && !connected(epoch)) stop();
        imu_command_t cmd;
        if (events & 2) {
            while (xQueueReceive(commands, &cmd, 0) == pdTRUE) configure(cmd);
        }
        if ((events & 1) && rate) {
            sample();
        }
    }
}

void imu_identity_changed(void)
{
    // Only the TCP parser produces commands. Cancel pending starts before
    // queuing the stop, including when a sensor reset is still in progress.
    if (worker) {
        xQueueReset(commands);
        imu_request(0, tcp_protocol_connection_epoch());
    }
}

void imu_request(uint64_t hz, uint32_t session)
{
    if (!commands) commands = xQueueCreate(8, sizeof(imu_command_t));
    if (!commands || (!worker && xTaskCreate(imu_task, "imu", 4096, NULL, 5, &worker) != pdPASS)) {
        respond(IMU_RESOURCE, 0, session);
        return;
    }
    imu_command_t cmd = {.hz = hz, .epoch = session};
    if (xQueueSend(commands, &cmd, pdMS_TO_TICKS(300)) == pdTRUE) {
        xTaskNotify(worker, 2, eSetBits);
    } else {
        respond(IMU_RESOURCE, 0, session);
    }
}
