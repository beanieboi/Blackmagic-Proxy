cmake_minimum_required(VERSION 3.22)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(bm-proxy)

# CONFIG_LOG_MAXIMUM_LEVEL_DEBUG would make the panic-time core dump writer print every
# segment over UART (slow enough for the RTC WDT to kill the dump) and flood the log ring.
idf_component_get_property(coredump_lib espcoredump COMPONENT_LIB)
target_compile_definitions(${coredump_lib} PRIVATE LOG_LOCAL_LEVEL=ESP_LOG_INFO)
