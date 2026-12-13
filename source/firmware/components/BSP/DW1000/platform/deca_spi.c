/*! ----------------------------------------------------------------------------
 * @file    deca_spi.c
 * @brief   SPI access functions
 *
 * @attention
 *
 * Copyright 2015 (c) DecaWave Ltd, Dublin, Ireland.
 *
 * All rights reserved.
 *
 * @author DecaWave
 * 
 * Modified for ESP32-S3 platform
 */

#include "deca_spi.h"
#include "deca_device_api.h"
#include "deca_types.h"
#include "port.h"

#include "driver/spi_master.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "rom/ets_sys.h"  /* For ets_delay_us */
#include <string.h>

static const char *TAG = "DW1000_SPI";

static esp_err_t spi_write_combined(spi_device_handle_t spi,
                                    uint16 headerLength,
                                    const uint8 *headerBuffer,
                                    uint32 bodyLength,
                                    const uint8 *bodyBuffer)
{
    size_t total_length = (size_t)headerLength + (size_t)bodyLength;
    uint8_t *tx_buffer;
    spi_transaction_t trans;
    esp_err_t ret;

    if (total_length == 0) {
        return ESP_OK;
    }

    tx_buffer = (uint8_t *)heap_caps_malloc(total_length, MALLOC_CAP_DMA);
    if (tx_buffer == NULL) {
        return ESP_ERR_NO_MEM;
    }

    if (headerLength > 0) {
        memcpy(tx_buffer, headerBuffer, headerLength);
    }
    if (bodyLength > 0) {
        memcpy(tx_buffer + headerLength, bodyBuffer, bodyLength);
    }

    memset(&trans, 0, sizeof(trans));
    trans.length = total_length * 8;
    trans.tx_buffer = tx_buffer;
    ret = spi_device_polling_transmit(spi, &trans);

    heap_caps_free(tx_buffer);

    return ret;
}

static esp_err_t spi_read_combined(spi_device_handle_t spi,
                                   uint16 headerLength,
                                   const uint8 *headerBuffer,
                                   uint32 readlength,
                                   uint8 *readBuffer)
{
    size_t total_length = (size_t)headerLength + (size_t)readlength;
    uint8_t *tx_buffer;
    uint8_t *rx_buffer;
    spi_transaction_t trans;
    esp_err_t ret;

    if (total_length == 0) {
        return ESP_OK;
    }

    tx_buffer = (uint8_t *)heap_caps_calloc(total_length, 1, MALLOC_CAP_DMA);
    if (tx_buffer == NULL) {
        return ESP_ERR_NO_MEM;
    }

    rx_buffer = (uint8_t *)heap_caps_malloc(total_length, MALLOC_CAP_DMA);
    if (rx_buffer == NULL) {
        heap_caps_free(tx_buffer);
        return ESP_ERR_NO_MEM;
    }

    if (headerLength > 0) {
        memcpy(tx_buffer, headerBuffer, headerLength);
    }

    memset(&trans, 0, sizeof(trans));
    trans.length = total_length * 8;
    trans.tx_buffer = tx_buffer;
    trans.rx_buffer = rx_buffer;
    ret = spi_device_polling_transmit(spi, &trans);

    if ((ret == ESP_OK) && (readlength > 0)) {
        memcpy(readBuffer, rx_buffer + headerLength, readlength);
    }

    heap_caps_free(rx_buffer);
    heap_caps_free(tx_buffer);

    return ret;
}

/****************************************************************************//**
 *
 *                              DW1000 SPI section
 *
 *******************************************************************************/

/*! ------------------------------------------------------------------------------------------------------------------
 * Function: openspi()
 *
 * Low level abstract function to open and initialise access to the SPI device.
 * returns 0 for success, or -1 for error
 */
int openspi(void)
{
    /* SPI is initialized in port.c peripherals_init() */
    return 0;
}

/*! ------------------------------------------------------------------------------------------------------------------
 * Function: closespi()
 *
 * Low level abstract function to close the the SPI device.
 * returns 0 for success, or -1 for error
 */
int closespi(void)
{
    return 0;
}

/*! ------------------------------------------------------------------------------------------------------------------
 * Function: writetospi()
 *
 * Low level abstract function to write to the SPI
 * Takes two separate byte buffers for write header and write data
 * returns 0 for success
 */
int writetospi(uint16 headerLength,
               const uint8 *headerBuffer,
               uint32 bodyLength,
               const uint8 *bodyBuffer)
{
    spi_device_handle_t spi = get_dw_spi_handle();
    if (spi == NULL) {
        ESP_LOGE(TAG, "SPI handle is NULL");
        return -1;
    }

    decaIrqStatus_t stat;
    stat = decamutexon();

    /* Set CS low */
    port_SPIx_clear_chip_select();
    
    /* Small delay after CS goes low for DW1000 setup time */
    ets_delay_us(1);

    esp_err_t ret = spi_write_combined(spi, headerLength, headerBuffer, bodyLength, bodyBuffer);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "SPI combined write failed: %d", ret);
        port_SPIx_set_chip_select();
        decamutexoff(stat);
        return -1;
    }

    /* Small delay before CS goes high for DW1000 hold time */
    // ets_delay_us(1);
    
    /* Set CS high */
    port_SPIx_set_chip_select();

    decamutexoff(stat);

    return 0;
}

/*! ------------------------------------------------------------------------------------------------------------------
 * Function: readfromspi()
 *
 * Low level abstract function to read from the SPI
 * Takes two separate byte buffers for write header and read data
 * returns the offset into read buffer where first byte of read data may be found,
 * or returns 0
 */
int readfromspi(uint16 headerLength,
                const uint8 *headerBuffer,
                uint32 readlength,
                uint8 *readBuffer)
{
    spi_device_handle_t spi = get_dw_spi_handle();
    if (spi == NULL) {
        ESP_LOGE(TAG, "SPI handle is NULL");
        return -1;
    }

    decaIrqStatus_t stat;
    stat = decamutexon();

    /* Set CS low */
    port_SPIx_clear_chip_select();
    
    /* Small delay after CS goes low for DW1000 setup time */
    ets_delay_us(1);

    esp_err_t ret = spi_read_combined(spi, headerLength, headerBuffer, readlength, readBuffer);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "SPI combined read failed: %d", ret);
        port_SPIx_set_chip_select();
        decamutexoff(stat);
        return -1;
    }

    /* Small delay before CS goes high for DW1000 hold time */
    ets_delay_us(1);
    
    /* Set CS high */
    port_SPIx_set_chip_select();

    decamutexoff(stat);

    return 0;
}

/****************************************************************************//**
 *
 *                              END OF DW1000 SPI section
 *
 *******************************************************************************/
