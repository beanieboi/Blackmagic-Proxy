cmake_minimum_required(VERSION 3.22)

# Site credentials (e.g. the onsite WiFi, CONFIG_BMP_STA2_*) live in a gitignored
# sdkconfig.local, appended to whatever SDKCONFIG_DEFAULTS the build uses. Defaults only
# fill keys missing from sdkconfig: after editing it, delete the build dir's sdkconfig.
if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.local")
    if(NOT SDKCONFIG_DEFAULTS)
        set(SDKCONFIG_DEFAULTS "sdkconfig.defaults")
    endif()
    list(APPEND SDKCONFIG_DEFAULTS "sdkconfig.local")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(bm-proxy)

# CONFIG_LOG_MAXIMUM_LEVEL_DEBUG would make the panic-time core dump writer print every
# segment over UART (slow enough for the RTC WDT to kill the dump) and flood the log ring.
idf_component_get_property(coredump_lib espcoredump COMPONENT_LIB)
target_compile_definitions(${coredump_lib} PRIVATE LOG_LOCAL_LEVEL=ESP_LOG_INFO)

# TinyUSB drops ISR events when its queue (default 16) is full; a lost transfer-complete
# wedges that endpoint. Lots of headroom is cheap (12 B per entry).
idf_component_get_property(tusb_lib espressif__esp_tinyusb COMPONENT_LIB)
target_compile_definitions(${tusb_lib} PRIVATE CFG_TUD_TASK_QUEUE_SZ=64)
