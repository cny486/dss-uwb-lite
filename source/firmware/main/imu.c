#include "imu.h"
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "sdkconfig.h"
#include "driver/gpio.h"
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
enum { REG_DIV = 0x19, REG_FIFO_EN = 0x23, REG_INT_PIN = 0x37,
       REG_INT_EN = 0x38, REG_INT_STATUS = 0x3a, REG_ACCEL = 0x3b,
       REG_USER = 0x6a, REG_POWER = 0x6b, REG_COUNT = 0x72,
       REG_FIFO = 0x74, REG_ID = 0x75 };
enum { SAMPLE_BYTES = 14, BATCH_LIMIT = 8, TX_HEADROOM = 16 };
static QueueHandle_t commands;
static TaskHandle_t worker;
static esp_timer_handle_t timer;
static i2c_master_bus_handle_t bus;
static i2c_master_dev_handle_t device;
static uint32_t epoch, sequence;
static uint16_t rate;
static bool wide_accel;
// IMUC bit 16 requests ±16 g. Legacy hosts leave it clear. Older devices
// reject the extended rate with IMU_INVALID, allowing a single 8 g retry.
enum { IMU_WIDE_FLAG = 1U << 16 };
static int64_t origin_us;
static uint64_t slot;
enum { IMU_MAX_HZ = 2000, IMU_BATCH_HZ = 250, IMU_MAX_READ_ERRORS = 3 };
static uint8_t batch[((IMU_MAX_HZ + IMU_BATCH_HZ - 1) / IMU_BATCH_HZ) * 33];
static unsigned read_errors;
static size_t used;
static uint64_t last_us;
static struct {
    uint32_t samples, tx_busy, tx_failed, io_failed, late, overflow;
    size_t peak_pending;
    uint64_t next_report, max_gap;
} stats;

static void flush_samples(void)
{
    if (!used) return;
    // Account for dropped samples, not just the number of queue entries.
    size_t pending = tcp_data_queue_pending(tcp_outgoing_queue);
    if (pending > stats.peak_pending) stats.peak_pending = pending;
    if (pending >= TCP_MAIN_TX_RECORDS - TX_HEADROOM) stats.tx_busy += used / 33;
    else if (!tcp_queue_session_frame(batch, used, epoch)) stats.tx_failed += used / 33;
    used = 0;
}

static void report_stats(bool final)
{
    uint64_t now = esp_timer_get_time();
    if (!final && now < stats.next_report) return;
    stats.next_report = now + 10000000;
    if (!final && !stats.tx_busy && !stats.tx_failed && !stats.late && !stats.io_failed) return;
    printf("IMU epoch=%" PRIu32 " hz=%u samples=%" PRIu32 " max_gap_us=%" PRIu64
           " late=%" PRIu32 " tx_peak=%zu tx_busy=%" PRIu32 " tx_failed=%" PRIu32
           " i2c_errors=%" PRIu32 " overflow=%" PRIu32 "\n",
           epoch, rate, stats.samples, stats.max_gap, stats.late, stats.peak_pending,
           stats.tx_busy, stats.tx_failed, stats.io_failed, stats.overflow);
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

static esp_err_t write_reg(uint8_t reg, uint8_t value)
{
    const uint8_t cmd[] = {reg, value};
    return i2c_master_transmit(device, cmd, sizeof(cmd), 30);
}

#if CONFIG_DSS_IMU_FIFO
static uint8_t chip_id;
static bool fifo_active;
#if CONFIG_DSS_IMU_INT_GPIO >= 0
// Reuse the GPIO ISR service installed by main_code.c. No I2C or TCP in ISR.
static const gpio_num_t int_pin = CONFIG_DSS_IMU_INT_GPIO;
static bool irq_installed;
static portMUX_TYPE irq_lock = portMUX_INITIALIZER_UNLOCKED;
static uint64_t ready_us;

static void data_ready(void *arg)
{
    BaseType_t wake = pdFALSE;
    portENTER_CRITICAL_ISR(&irq_lock);
    ready_us = esp_timer_get_time();
    portEXIT_CRITICAL_ISR(&irq_lock);
    xTaskNotifyFromISR((TaskHandle_t)arg, 1, eSetBits, &wake);
    if (wake) portYIELD_FROM_ISR();
}
#endif

static void disable_fifo(void)
{
    if (!fifo_active) return;
#if CONFIG_DSS_IMU_INT_GPIO >= 0
    if (irq_installed) {
        gpio_intr_disable(int_pin);
        gpio_isr_handler_remove(int_pin);
        gpio_reset_pin(int_pin);
        irq_installed = false;
    }
#endif
    write_reg(REG_INT_EN, 0);
    write_reg(REG_FIFO_EN, 0);
    write_reg(REG_USER, 0);
    write_reg(REG_USER, 0x04);
    fifo_active = false;
}

static uint8_t enable_fifo(uint16_t hz)
{
    // RM-MPU-6000A-EN: DLPF=3 -> 1 kHz / (1 + SMPLRT_DIV).
    // Reset only with USER_CTRL.FIFO_EN clear. Keep I2C_IF_DIS clear.
    fifo_active = true;
    uint8_t divider = 1000U / hz - 1U;
    uint8_t check;
    if (write_reg(REG_USER, 0) != ESP_OK || write_reg(REG_USER, 0x04) != ESP_OK ||
        write_reg(REG_DIV, divider) != ESP_OK || read_regs(REG_DIV, &check, 1) != ESP_OK ||
        check != divider || write_reg(REG_INT_PIN, 0) != ESP_OK ||
        read_regs(REG_INT_STATUS, &check, 1) != ESP_OK) return IMU_IO;
#if CONFIG_DSS_IMU_INT_GPIO >= 0
    if (!GPIO_IS_VALID_GPIO(int_pin) || int_pin == 17 || int_pin == 18 ||
        int_pin == 21 || int_pin == 36 || int_pin == 38 || int_pin == 39 ||
        int_pin == 40 || int_pin == 45 || int_pin == 47 || int_pin == 4 ||
        int_pin == 5) return IMU_INVALID;
    gpio_config_t io = { .pin_bit_mask = 1ULL << int_pin, .mode = GPIO_MODE_INPUT,
                         .pull_down_en = GPIO_PULLDOWN_ENABLE, .intr_type = GPIO_INTR_POSEDGE };
    portENTER_CRITICAL(&irq_lock);
    ready_us = 0;
    portEXIT_CRITICAL(&irq_lock);
    if (gpio_config(&io) != ESP_OK) return IMU_RESOURCE;
    if (gpio_isr_handler_add(int_pin, data_ready, xTaskGetCurrentTaskHandle()) != ESP_OK) {
        gpio_reset_pin(int_pin);
        return IMU_RESOURCE;
    }
    irq_installed = true;
#endif
    // 0xf8 retains XYZ, temperature, gyro XYZ in register order.
    if (write_reg(REG_FIFO_EN, 0xf8) != ESP_OK || write_reg(REG_USER, 0x40) != ESP_OK ||
        write_reg(REG_INT_EN, CONFIG_DSS_IMU_INT_GPIO >= 0 ? 0x11 : 0x10) != ESP_OK)
        return IMU_IO;
    return IMU_OK;
}
#endif

static void pause_sampling(void)
{
    used = 0;
    if (rate) {
        esp_timer_stop(timer);
        report_stats(true);
        rate = 0;
    }
#if CONFIG_DSS_IMU_FIFO
    disable_fifo();
#endif
}

static void stop(void)
{
    pause_sampling();
    if (device) {
        write_reg(REG_POWER, 0x40); // SLEEP
        i2c_master_bus_rm_device(device);
        device = NULL;
    }
    if (bus) {
        i2c_del_master_bus(bus);
        bus = NULL;
    }
}

static uint8_t start_sensor(uint16_t hz, bool wide)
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
        if (rc == ESP_OK) {
#if CONFIG_DSS_IMU_FIFO
            chip_id = id;
#endif
            break;
        }
        i2c_master_bus_rm_device(device);
        device = NULL;
    }
    if (!device || write_reg(REG_POWER, 0x80) != ESP_OK) return IMU_IO;
    vTaskDelay(pdMS_TO_TICKS(110));
    if (write_reg(REG_POWER, 1) != ESP_OK) return IMU_IO; // PLL X gyro
    vTaskDelay(pdMS_TO_TICKS(50));
    // MPU6050: only write 0x19..0x1c. DLPF=0 enables 8 kHz gyro
    // updates, but acceleration remains at 1 kHz even in this mode.
    const uint8_t setup[] = {REG_DIV, 0, hz > 1000 ? 0 : 3, 0x10, wide ? 0x18 : 0x10};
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
    const bool wide = (cmd.hz & IMU_WIDE_FLAG) != 0;
    cmd.hz &= ~(uint64_t)IMU_WIDE_FLAG;
    if (cmd.hz > IMU_MAX_HZ) { respond(IMU_INVALID, rate, epoch); return; }
    if (rate) flush_samples();
    if (rate && wide != wide_accel) stop();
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
        pause_sampling();
    } else {
        uint8_t status = start_sensor((uint16_t)cmd.hz, wide);
        if (status != IMU_OK || !connected(epoch)) {
            stop();
            respond(status, 0, epoch);
            return;
        }
        wide_accel = wide;
        sequence = 0;
    }
    uint32_t poll_us = (1000000U + cmd.hz / 2) / cmd.hz;
#if CONFIG_DSS_IMU_FIFO
    // DLPF=3: FIFO needs an exact 8-bit divider. Restore full snapshot
    // speed when switching away from a previously divided FIFO clock.
    if (chip_id == 0x68 && 1000U % cmd.hz == 0 && 1000U / cmd.hz <= 256) {
        uint8_t status = enable_fifo(cmd.hz);
        if (status != IMU_OK) {
            stop();
            respond(status, 0, epoch);
            return;
        }
        // Keep a watchdog even in IRQ mode. A missing wire cannot stall the task.
        if (CONFIG_DSS_IMU_INT_GPIO >= 0) poll_us *= 3;
        else if (poll_us < 10000) poll_us = 10000;
    } else if (write_reg(REG_DIV, 0) != ESP_OK) {
        stop();
        respond(IMU_IO, 0, epoch);
        return;
    }
#endif
    memset(&stats, 0, sizeof(stats));
    stats.next_report = esp_timer_get_time() + 10000000;
    read_errors = 0;
    origin_us = esp_timer_get_time();
    slot = 1;
    last_us = 0;
    if (esp_timer_start_periodic(timer, poll_us) != ESP_OK) {
        stop();
        respond(IMU_RESOURCE, 0, epoch);
        return;
    }
    rate = cmd.hz;
    respond(IMU_OK, rate, epoch);
}

static void publish(const uint8_t *data, uint64_t us)
{
    if (last_us) {
        uint64_t gap = us - last_us;
        if (gap > stats.max_gap) stats.max_gap = gap;
        if (gap > 1500000U / rate) ++stats.late;
    }
    last_us = us;
    ++stats.samples;
    // Leave room in the shared queue for UWB, control and IMUS replies.
    // Keep incrementing sequence on a drop to make it visible at the host.
    const uint32_t seq = sequence++;
    uint8_t frame[33] = {'I','M','U',wide_accel ? 'W' : 'D'};
    for (unsigned i = 0; i < 4; ++i) frame[7-i] = seq >> (8*i);
    for (unsigned i = 0; i < 8; ++i) frame[15-i] = us >> (8*i);
    memcpy(frame + 16, data, 6);
    memcpy(frame + 22, data + 8, 6);
    // MPU6050 temperature in signed centi-degrees, independent of ID.
    const int32_t raw = (int16_t)((data[6] << 8) | data[7]);
    const uint16_t temp = (uint16_t)(3653 + raw * 100 / 340);
    frame[28] = temp >> 8;
    frame[29] = temp & 255;
    memcpy(frame + 30, "EOF", 3);
    if (!connected(epoch)) return;
    memcpy(batch + used, frame, sizeof(frame));
    used += sizeof(frame);
    // At most eight samples per queue entry; keep low rates immediate.
    if (used >= sizeof(frame) * ((rate + IMU_BATCH_HZ - 1U) / IMU_BATCH_HZ)) flush_samples();
}

static void io_error(void)
{
    ++stats.io_failed;
    stop();
    respond(IMU_IO, 0, epoch);
}

#if CONFIG_DSS_IMU_FIFO
static bool fifo_valid(void)
{
    uint8_t status;
    if (read_regs(REG_INT_STATUS, &status, 1) != ESP_OK) {
        io_error();
        return false;
    }
    if (status & 0x10) {
        // Oldest bytes were overwritten; alignment and yaw continuity are lost.
        ++stats.overflow;
        stop();
        respond(IMU_IO, 0, epoch);
        return false;
    }
    return true;
}

static void drain_fifo(void)
{
    if (!fifo_valid()) return;
    uint8_t count[2], data[SAMPLE_BYTES * BATCH_LIMIT];
    const uint32_t period = 1000000U / rate;
    uint64_t anchor = esp_timer_get_time();
#if CONFIG_DSS_IMU_INT_GPIO >= 0
    portENTER_CRITICAL(&irq_lock);
    uint64_t irq = ready_us;
    portEXIT_CRITICAL(&irq_lock);
    if (irq && irq <= anchor && anchor - irq < period) anchor = irq;
#endif
    // FIFO_COUNT_H latches both bytes. Never read a partial or empty sample.
    if (read_regs(REG_COUNT, count, sizeof(count)) != ESP_OK) {
        io_error();
        return;
    }
    unsigned frames = ((count[0] << 8) | count[1]) / SAMPLE_BYTES;
    if (!frames) return;
    if (frames > 1024 / SAMPLE_BYTES || anchor <= (frames - 1) * period) {
        io_error();
        return;
    }
    uint64_t first = anchor - (frames - 1) * period;
    // While the hardware FIFO is intact the sample clock is continuous.
    // Smooth sub-period polling jitter without inventing time across a stall.
    if (last_us) {
        const uint64_t expected = last_us + period;
        const int64_t error = (int64_t)first - (int64_t)expected;
        if (error > -(int64_t)period && error < period) first = expected + error / 8;
        if (first <= last_us) {
            io_error();
            return;
        }
    }
    // Bound each I2C transfer and give pending stop/rate changes a chance.
    const unsigned n = frames > BATCH_LIMIT ? BATCH_LIMIT : frames;
    if (read_regs(REG_FIFO, data, n * SAMPLE_BYTES) != ESP_OK) {
        // Read may have advanced the FIFO by a partial frame. Never retry blindly.
        io_error();
        return;
    }
    if (!fifo_valid()) return;
    for (unsigned i = 0; i < n; ++i) publish(data + i * SAMPLE_BYTES, first + i * period);
    if (frames > n) xTaskNotify(xTaskGetCurrentTaskHandle(), 1, eSetBits);
}
#endif

static void sample(void)
{
#if CONFIG_DSS_IMU_FIFO
    if (fifo_active) {
        drain_fifo();
        return;
    }
#endif
    // A delayed worker can coalesce ticks. Count skipped periods, never replay them.
    const int64_t now = esp_timer_get_time();
    const uint32_t period = (1000000U + rate / 2) / rate;
    const uint64_t due = (now - origin_us + period / 2) / period;
    if (due < slot) return;
    sequence += (uint32_t)(due - slot);
    slot = due + 1;
    uint8_t data[SAMPLE_BYTES];
    if (read_regs(REG_ACCEL, data, sizeof(data)) != ESP_OK) {
        flush_samples();
        if (++read_errors < IMU_MAX_READ_ERRORS) {
            ++sequence;
            ++stats.io_failed;
        } else io_error();
        return;
    }
    read_errors = 0;
    publish(data, esp_timer_get_time());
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
            if (rate) report_stats(false);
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
