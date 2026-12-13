# ESP-IDF component CMakeLists.txt for Middlewares

set(COMPONENT_SRCS
    "DW1000/dw1000.c"
)

set(COMPONENT_INCLUDE_DIRS
    "DW1000"
)

idf_component_register(
    SRCS ${COMPONENT_SRCS}
    INCLUDE_DIRS ${COMPONENT_INCLUDE_DIRS}
    REQUIRES BSP driver esp_timer freertos
)
