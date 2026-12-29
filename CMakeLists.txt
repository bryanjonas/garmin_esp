cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(garmin_esp)

# M5 Launcher names its shared NVS partition apps_nvs. Redirect the default
# NVS API on Cardputer so IDF Wi-Fi, NimBLE, and application settings use it.
if(CONFIG_IDF_TARGET_ESP32S3)
    target_link_options(${CMAKE_PROJECT_NAME}.elf PRIVATE "LINKER:--wrap=nvs_open")
endif()
