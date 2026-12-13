/*! ----------------------------------------------------------------------------
 * @file    port.h
 * @brief   HW specific definitions and functions for portability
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


#ifndef PORT_H_
#define PORT_H_

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <string.h>
#include <stdbool.h>
#include "compiler.h"

/* ESP-IDF includes */
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

/* DW1000 IRQ handler type. */
typedef void (*port_deca_isr_t)(void);

/* DW1000 IRQ handler declaration. */
extern port_deca_isr_t port_deca_isr;

/*! ------------------------------------------------------------------------------------------------------------------
 * @fn port_set_deca_isr()
 *
 * @brief This function is used to install the handling function for DW1000 IRQ.
 *
 * NOTE:
 *   - The user application must ensure that a proper handler is set by calling 
 *     this function before any DW1000 IRQ occurs!
 *   - This function makes sure the DW1000 IRQ line is deactivated while the handler is installed.
 *
 * @param deca_isr function pointer to DW1000 interrupt handler to install
 *
 * @return none
 */
void port_set_deca_isr(port_deca_isr_t deca_isr);

#define BUFFLEN     (64)
#define BUF_SIZE    (64)

/****************************************************************************//**
 *
 *                                 Types definitions
 *
 *******************************************************************************/
typedef uint64_t        uint64 ;
typedef int64_t         int64 ;

#ifndef FALSE
#define FALSE               0
#endif

#ifndef TRUE
#define TRUE                1
#endif

/* LED enumeration - simplified for single LED */
typedef enum
{
    LED_PC13,  /* Main LED - can be mapped to any GPIO */
    LED_ALL,
    LEDn
} led_t;

/****************************************************************************//**
 *
 *                              MACRO - Pin definitions for ESP32-S3
 *
 * Pin mapping:
 *   IRQ  -> IO40
 *   CLK  -> IO43 (SPI CLK)
 *   MISO -> IO39
 *   MOSI -> IO38
 *   CSN  -> IO44
 *   RSTN -> IO36
 *
 *******************************************************************************/

/* DW1000 SPI Pin Definitions */
#define DW_SPI_HOST         SPI3_HOST
#define DW_SPI_CLK_PIN      GPIO_NUM_21 //26 //43 //21
#define DW_SPI_MISO_PIN     GPIO_NUM_39 //39
#define DW_SPI_MOSI_PIN     GPIO_NUM_38 //38 
#define DW_SPI_CS_PIN       GPIO_NUM_45 //21 //44 //45

/* DW1000 IRQ Pin - IO40 */
#define DW_IRQ_PIN          GPIO_NUM_40

/* DW1000 RESET Pin - IO36 */
#define DW_RESET_PIN        GPIO_NUM_36

/* LED Pin - can be mapped to any available GPIO, using built-in LED if available */
#define DW_LED_PIN          GPIO_NUM_48  /* Adjust as needed for your board */

/* SPI Clock Speeds */
/* DW1000 requires SPI clock < 3MHz during initialization (before PLL lock) */
/* Using 1MHz for maximum reliability during init */
#define DW_SPI_SLOW_RATE    (2 * 1000 * 1000)   /* 2 MHz for initialization - very conservative */
#define DW_SPI_FAST_RATE    (20 * 1000 * 1000)  /* 20 MHz for normal operation */

/****************************************************************************//**
 *
 *                              MACRO function
 *
 *******************************************************************************/

/* NSS pin is SW controllable */
#define port_SPIx_set_chip_select()     gpio_set_level(DW_SPI_CS_PIN, 1)
#define port_SPIx_clear_chip_select()   gpio_set_level(DW_SPI_CS_PIN, 0)

/****************************************************************************//**
 *
 *                              port function prototypes
 *
 *******************************************************************************/

void Sleep(uint32_t Delay);
uint32_t portGetTickCnt(void);
int usleep_dw(unsigned int usec);

void port_wakeup_dw1000(void);
void port_wakeup_dw1000_fast(void);

esp_err_t port_set_dw1000_slowrate(void);
esp_err_t port_set_dw1000_fastrate(void);

void process_deca_irq(void);

void led_on(led_t led);
void led_off(led_t led);

int  peripherals_init(void);
void spi_peripheral_init(void);

void setup_DW1000RSTnIRQ(int enable);
void reset_DW1000(void);

/* DW1000 SPI bug fix - must be called after reset/init */
esp_err_t dw1000_spi_fix_bug(void);

uint32_t port_GetEXT_IRQStatus(void);
uint32_t port_CheckEXT_IRQ(void);
void port_DisableEXT_IRQ(void);
void port_EnableEXT_IRQ(void);

/* SPI handle accessor for deca_spi.c */
spi_device_handle_t get_dw_spi_handle(void);

#ifdef __cplusplus
}
#endif

#endif /* PORT_H_ */
