#include <string.h>
#include <stdio.h>  

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"

#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"

#include "nvs_flash.h"

#include "lwip/err.h"
#include "lwip/sys.h"
#include "lwip/sockets.h"
#include <lwip/netdb.h>

#include "driver/gpio.h"

#include "net_utils_ls.h"

#include <stdint.h> // Include this at the top of the file if not already included

#include "dss_str.h"

#include "esp_now.h"

#include "esp_timer.h"
#include <soc/timer_group_struct.h>

#include "declaration_of_paramters.h"
#include "esp_mesh.h"
#include "constchar.h"


#define send_bit BIT0

void wifi_mesh_init();