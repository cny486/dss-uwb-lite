idf_component_register(SRCS "device_status.c" "system_state.c" "sync_test.c" "cpu_drift.c" "control.c" "constchar.c" "nvs.c" "sdcard.c" "seismic_data_util.c" "net_utils_ls.c" "tcp_transport.c" "tcp_protocol.c" "main_code.c" "gps.c" "rmt.c" "ir_nec_encoder.c" "espnow.c" "wifimesh.c" "adcvol.c" "nonadc.c" "ads1220.c" "OTA.c" "LED.c" "tpl0401a.c" "sleep.c" "uwb.c" "uwb_dw1000.c" "idf_compat_timer.c"
                    INCLUDE_DIRS "."
                    REQUIRES BSP Middlewares esp_wifi nvs_flash esp_https_ota fatfs esp_adc app_update spi_flash esp_driver_gptimer esp_driver_i2c esp_driver_uart esp_driver_rmt esp_driver_gpio esp_driver_spi
                    )
target_sources(${COMPONENT_LIB} PRIVATE "sd_tx_diagnostics.c" "imu.c")


