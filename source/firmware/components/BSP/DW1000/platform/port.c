/*! ----------------------------------------------------------------------------
 * @file    port.c
 * @brief   HW specific definitions and functions for portability
 *
 * @attention
 *
 * Copyright 2016 (c) DecaWave Ltd, Dublin, Ireland.
 *
 * All rights reserved.
 *
 * @author DecaWave
 * 
 * Modified for ESP32-S3 platform
 */

#include "port.h"
#include "deca_device_api.h"
#include "deca_regs.h"
#include "esp_timer.h"
#include "rom/ets_sys.h"

static const char *TAG = "DW1000_PORT";

/****************************************************************************//**
 *
 *                              APP global variables
 *
 *******************************************************************************/

/* SPI device handle */
static spi_device_handle_t dw_spi_handle = NULL;
static spi_bus_config_t spi_bus_cfg;
static spi_device_interface_config_t spi_dev_cfg;

/* IRQ enabled status */
static volatile bool irq_enabled = false;

/* Current SPI speed */
static int current_spi_speed = DW_SPI_SLOW_RATE;

/****************************************************************************//**
 *
 *                  Port private variables and function prototypes
 *
 *******************************************************************************/

static void IRAM_ATTR dw1000_isr_handler(void *arg);

/****************************************************************************//**
 *
 *                              Time section
 *
 *******************************************************************************/

/* @fn    portGetTickCnt
 * @brief wrapper to read system tick counter in milliseconds
 */
uint32_t portGetTickCnt(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

/* @fn    usleep_dw
 * @brief precise microsecond delay
 */
int usleep_dw(unsigned int usec)
{
    ets_delay_us(usec);
    return 0;
}

/* @fn    Sleep
 * @brief Sleep delay in ms using FreeRTOS vTaskDelay
 */
void Sleep(uint32_t x)
{
    vTaskDelay(pdMS_TO_TICKS(x));
}

/****************************************************************************//**
 *
 *                              END OF Time section
 *
 *******************************************************************************/

/****************************************************************************//**
 *
 *                              Configuration section
 *
 *******************************************************************************/

/* @fn    peripherals_init
 * @brief Initialize all peripherals (GPIO, SPI) for DW1000
 */
int peripherals_init(void)
{
    esp_err_t ret;

    /* Configure LED GPIO */
    gpio_config_t led_conf = {
        .pin_bit_mask = (1ULL << DW_LED_PIN),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE
    };
    gpio_config(&led_conf);
    gpio_set_level(DW_LED_PIN, 1);  /* LED off initially */

    /* Configure CS GPIO as output (manual control) */
    gpio_config_t cs_conf = {
        .pin_bit_mask = (1ULL << DW_SPI_CS_PIN),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE
    };
    gpio_config(&cs_conf);
    gpio_set_level(DW_SPI_CS_PIN, 1);  /* CS high (inactive) */

    /* Configure RESET GPIO as open-drain output */
    gpio_config_t rst_conf = {
        .pin_bit_mask = (1ULL << DW_RESET_PIN),
        .mode = GPIO_MODE_OUTPUT_OD,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE
    };
    gpio_config(&rst_conf);
    gpio_set_level(DW_RESET_PIN, 1);  /* Reset inactive */

    /* Configure IRQ GPIO as input with rising edge interrupt */
    gpio_config_t irq_conf = {
        .pin_bit_mask = (1ULL << DW_IRQ_PIN),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_NEGEDGE
    };
    gpio_config(&irq_conf);

    /* Install GPIO ISR service */
    ret = gpio_install_isr_service(ESP_INTR_FLAG_IRAM);
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "Failed to install GPIO ISR service: %d", ret);
        return -1;
    }

    /* Add ISR handler for DW1000 IRQ pin */
    
    ret = gpio_isr_handler_add(DW_IRQ_PIN, dw1000_isr_handler, NULL);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to add IRQ handler: %d", ret);
        return -1;
    }
        

    /* Disable IRQ initially */
    gpio_intr_disable(DW_IRQ_PIN);
    irq_enabled = false;

    /* Initialize SPI */
    spi_peripheral_init();

    ESP_LOGI(TAG, "Peripherals initialized");
    return 0;
}

/* @fn    spi_peripheral_init
 * @brief Initialize SPI bus and device for DW1000
 * @note  DW1000 uses SPI Mode 0 (CPOL=0, CPHA=0), MSB first
 */
void spi_peripheral_init(void)
{
    esp_err_t ret;

    ESP_LOGI(TAG, "Initializing SPI bus...");
    ESP_LOGI(TAG, "  MOSI: GPIO%d, MISO: GPIO%d, CLK: GPIO%d", 
             DW_SPI_MOSI_PIN, DW_SPI_MISO_PIN, DW_SPI_CLK_PIN);

    /* SPI bus configuration */
    spi_bus_cfg.mosi_io_num = DW_SPI_MOSI_PIN;
    spi_bus_cfg.miso_io_num = DW_SPI_MISO_PIN;
    spi_bus_cfg.sclk_io_num = DW_SPI_CLK_PIN;
    spi_bus_cfg.quadwp_io_num = -1;
    spi_bus_cfg.quadhd_io_num = -1;
    spi_bus_cfg.max_transfer_sz = 1024;
    spi_bus_cfg.flags = SPICOMMON_BUSFLAG_MASTER;

    /* Initialize SPI bus with DMA so larger DW1000 transactions can succeed. */
    ret = spi_bus_initialize(DW_SPI_HOST, &spi_bus_cfg, SPI_DMA_CH_AUTO);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "SPI bus init failed: %d", ret);
        return;
    }

    /* SPI device configuration - start with slow rate */
    memset(&spi_dev_cfg, 0, sizeof(spi_dev_cfg));
    spi_dev_cfg.clock_speed_hz = DW_SPI_SLOW_RATE;
    spi_dev_cfg.mode = 0;                       /* SPI mode 0 (CPOL=0, CPHA=0) */
    spi_dev_cfg.spics_io_num = -1;              /* Manual CS control */
    spi_dev_cfg.queue_size = 1;
    spi_dev_cfg.flags = 0;                      /* MSB first (default) */
    spi_dev_cfg.pre_cb = NULL;
    spi_dev_cfg.post_cb = NULL;
    spi_dev_cfg.input_delay_ns = 0;             /* No input delay */

    /* Add SPI device */
    ret = spi_bus_add_device(DW_SPI_HOST, &spi_dev_cfg, &dw_spi_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "SPI device add failed: %d", ret);
        return;
    }

    current_spi_speed = DW_SPI_SLOW_RATE;
    ESP_LOGI(TAG, "SPI initialized at %d Hz", current_spi_speed);
}

/* @fn    get_dw_spi_handle
 * @brief Get SPI device handle for use in deca_spi.c
 */
spi_device_handle_t get_dw_spi_handle(void)
{
    return dw_spi_handle;
}

/****************************************************************************//**
 *
 *                          End of configuration section
 *
 *******************************************************************************/

/****************************************************************************//**
 *
 *                          DW1000 port section
 *
 *******************************************************************************/

/* @fn      setup_DW1000RSTnIRQ
 * @brief   setup the DW_RESET pin mode
 *          0 - output Open collector mode (directly drive low/high)
 *          !0 - input mode (let DW1000 control it)
 */
void setup_DW1000RSTnIRQ(int enable)
{
    if (enable)
    {
        /* Configure RESET pin as input (let DW1000 control it) */
        gpio_set_direction(DW_RESET_PIN, GPIO_MODE_INPUT);
    }
    else
    {
        /* Configure RESET pin as open-drain output, set high (inactive) */
        gpio_set_direction(DW_RESET_PIN, GPIO_MODE_OUTPUT_OD);
        gpio_set_level(DW_RESET_PIN, 1);
    }
}

/* @fn      reset_DW1000
 * @brief   Reset DW1000 by driving RSTn pin low
 * @note    DW1000 requires minimum 10us reset pulse, we use 2ms for reliability
 *          After reset release, XTAL needs ~5ms to stabilize, we wait 10ms
 */
void reset_DW1000(void)
{
    //ESP_LOGI(TAG, "[RESET] Configuring reset pin as open-drain output");
    /* Configure GPIO used for DW1000 reset as open collector output */
    gpio_set_direction(DW_RESET_PIN, GPIO_MODE_OUTPUT_OD);

    //ESP_LOGI(TAG, "[RESET] Driving RSTn LOW for 2ms");
    /* Drive the RSTn pin low to reset DW1000 */
    gpio_set_level(DW_RESET_PIN, 0);

    /* Keep low for 2ms - much longer than minimum 10us for reliability */
    Sleep(1);

   // ESP_LOGI(TAG, "[RESET] Releasing RSTn (high-impedance)");
    /* Put the pin back to high (not active - high impedance) */
    /* This allows DW1000's internal pull-up to bring RSTn high */
    setup_DW1000RSTnIRQ(0);

    /* Wait for DW1000 to complete reset and XTAL to stabilize */
    /* DW1000 XTAL startup typically takes 5ms, we wait 10ms for safety */
   // ESP_LOGI(TAG, "[RESET] Waiting 10ms for XTAL stabilization");
    Sleep(10);
    
   // ESP_LOGI(TAG, "[RESET] Reset sequence complete");
}

/* @fn      led_off
 * @brief   switch off the led
 */
void led_off(led_t led)
{
    switch (led)
    {
    case LED_PC13:
    case LED_ALL:
        gpio_set_level(DW_LED_PIN, 1);  /* LED off (assuming active low) */
        break;
    default:
        break;
    }
}

/* @fn      led_on
 * @brief   switch on the led
 */
void led_on(led_t led)
{
    switch (led)
    {
    case LED_PC13:
    case LED_ALL:
        gpio_set_level(DW_LED_PIN, 0);  /* LED on (assuming active low) */
        break;
    default:
        break;
    }
}

/* @fn      port_wakeup_dw1000
 * @brief   "slow" waking up of DW1000 using DW_CS only
 */
void port_wakeup_dw1000(void)
{
    gpio_set_level(DW_SPI_CS_PIN, 0);  /* CS low */
    Sleep(1);
    gpio_set_level(DW_SPI_CS_PIN, 1);  /* CS high */
    Sleep(7);                          /* wait 7ms for DW1000 XTAL to stabilise */
}

/* @fn      port_wakeup_dw1000_fast
 * @brief   Fast waking up of DW1000 using DW_CS
 */
void port_wakeup_dw1000_fast(void)
{
    port_SPIx_clear_chip_select();  /* CS low */
    usleep_dw(500);
    port_SPIx_set_chip_select();    /* CS high */
    
    /* it takes ~35us in total for the DW1000 to lock the PLL, download AON and go to IDLE state */
    usleep_dw(35);
}

/* @fn      port_set_dw1000_slowrate
 * @brief   set slow SPI rate for DW1000 init
 */
esp_err_t port_set_dw1000_slowrate(void)
{
    esp_err_t ret;

    if (dw_spi_handle == NULL)
    {
        return ESP_ERR_INVALID_STATE;
    }

    if (current_spi_speed == DW_SPI_SLOW_RATE)
    {
        return ESP_OK;
    }

    /* Remove old device and add with new speed */
    ret = spi_bus_remove_device(dw_spi_handle);
    if (ret != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to remove SPI device for slow rate: %d", ret);
        return ret;
    }

    dw_spi_handle = NULL;
    spi_dev_cfg.clock_speed_hz = DW_SPI_SLOW_RATE;
    ret = spi_bus_add_device(DW_SPI_HOST, &spi_dev_cfg, &dw_spi_handle);
    if (ret != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to add SPI device for slow rate: %d", ret);
        return ret;
    }

    current_spi_speed = DW_SPI_SLOW_RATE;
    return ESP_OK;
}

/* @fn      port_set_dw1000_fastrate
 * @brief   set fast SPI rate for normal operation
 */
esp_err_t port_set_dw1000_fastrate(void)
{
    esp_err_t ret;

    if (dw_spi_handle == NULL)
    {
        return ESP_ERR_INVALID_STATE;
    }

    if (current_spi_speed == DW_SPI_FAST_RATE)
    {
        return ESP_OK;
    }

    /* Remove old device and add with new speed */
    ret = spi_bus_remove_device(dw_spi_handle);
    if (ret != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to remove SPI device for fast rate: %d", ret);
        return ret;
    }

    dw_spi_handle = NULL;
    spi_dev_cfg.clock_speed_hz = DW_SPI_FAST_RATE;
    ret = spi_bus_add_device(DW_SPI_HOST, &spi_dev_cfg, &dw_spi_handle);
    if (ret != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to add SPI device for fast rate: %d", ret);
        return ret;
    }

    current_spi_speed = DW_SPI_FAST_RATE;
    return ESP_OK;
}

/* @fn      dw1000_spi_fix_bug
 * @brief   Fix DW1000 SPI communication bug
 * @note    DW1000 has a known issue where SPI data gets shifted.
 *          Writing 0x1600 to SYS_CFG register fixes this.
 *          Must be called after every reset/initialization.
 *          Credit: 好好好@zhihu
 */
esp_err_t dw1000_spi_fix_bug(void)
{
    esp_err_t ret;

    /* Set SPI to high speed temporarily */
    ret = port_set_dw1000_fastrate();
    if (ret != ESP_OK)
    {
        return ret;
    }
    
    /* Set bit 10 in SYS_CFG register */
    dwt_write32bitreg(SYS_CFG_ID, 0x1600);
    
    /* Return to low speed */
    ret = port_set_dw1000_slowrate();
    if (ret != ESP_OK)
    {
        return ret;
    }
    
    return ESP_OK;
}

/****************************************************************************//**
 *
 *                          End APP port section
 *
 *******************************************************************************/

/****************************************************************************//**
 *
 *                              IRQ section
 *
 *******************************************************************************/

/* @fn      dw1000_isr_handler
 * @brief   GPIO ISR handler for DW1000 IRQ pin
 */
static void IRAM_ATTR dw1000_isr_handler(void *arg)
{
    if (port_deca_isr != NULL)
    {
        port_deca_isr();
    }
}

/* @fn      process_deca_irq
 * @brief   main call-back for processing of DW1000 IRQ
 *          it re-enters the IRQ routing and processes all events.
 *          After processing of all events, DW1000 will clear the IRQ line.
 */
void process_deca_irq(void)
{
    while (port_CheckEXT_IRQ() != 0)
    {
        if (port_deca_isr != NULL)
        {
            port_deca_isr();
        }
    }
}

/* @fn      port_DisableEXT_IRQ
 * @brief   wrapper to disable DW_IRQ pin IRQ
 */
void port_DisableEXT_IRQ(void)
{
    gpio_intr_disable(DW_IRQ_PIN);
    irq_enabled = false;
}

/* @fn      port_EnableEXT_IRQ
 * @brief   wrapper to enable DW_IRQ pin IRQ
 */
void port_EnableEXT_IRQ(void)
{
    gpio_intr_enable(DW_IRQ_PIN);
    irq_enabled = true;
}

/* @fn      port_GetEXT_IRQStatus
 * @brief   wrapper to read a DW_IRQ pin IRQ status
 */
uint32_t port_GetEXT_IRQStatus(void)
{
    return irq_enabled ? 1 : 0;
}

/* @fn      port_CheckEXT_IRQ
 * @brief   wrapper to read DW_IRQ input pin state
 */
uint32_t port_CheckEXT_IRQ(void)
{
    return gpio_get_level(DW_IRQ_PIN);
}

/****************************************************************************//**
 *
 *                              END OF IRQ section
 *
 *******************************************************************************/

/* DW1000 IRQ handler definition. */
port_deca_isr_t port_deca_isr = NULL;

/*! ------------------------------------------------------------------------------------------------------------------
 * @fn port_set_deca_isr()
 *
 * @brief This function is used to install the handling function for DW1000 IRQ.
 *
 * @param deca_isr function pointer to DW1000 interrupt handler to install
 *
 * @return none
 */
void port_set_deca_isr(port_deca_isr_t deca_isr)
{
    /* Check DW1000 IRQ activation status. */
    uint32_t en = port_GetEXT_IRQStatus();

    /* If needed, deactivate DW1000 IRQ during the installation of the new handler. */
    if (en)
    {
        port_DisableEXT_IRQ();
    }
    port_deca_isr = deca_isr;
    if (en)
    {
        port_EnableEXT_IRQ();
    }
}
