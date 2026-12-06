cmake_minimum_required(VERSION 3.16)

# Firmware version lives in version.txt (semver: MAJOR.MINOR.PATCH).
# ESP-IDF picks PROJECT_VER up for the app descriptor; the same number is
# packed into the 32-bit Zigbee OTA file version so OTA upgrades only move forward.
file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/version.txt" HAYSTACK_VERSION LIMIT_COUNT 1)
string(STRIP "${HAYSTACK_VERSION}" HAYSTACK_VERSION)
if(NOT HAYSTACK_VERSION MATCHES "^([0-9]+)\\.([0-9]+)\\.([0-9]+)$")
    message(FATAL_ERROR "version.txt must contain MAJOR.MINOR.PATCH, got '${HAYSTACK_VERSION}'")
endif()
set(PROJECT_VER "${HAYSTACK_VERSION}")
math(EXPR HAYSTACK_OTA_FILE_VERSION
     "(${CMAKE_MATCH_1} << 24) | (${CMAKE_MATCH_2} << 16) | (${CMAKE_MATCH_3} << 8)"
     OUTPUT_FORMAT HEXADECIMAL)

set(SDKCONFIG_DEFAULTS "sdkconfig.defaults;sdkconfig.mbedtls_minimal")

# Optional board preset (-D HAYSTACK_BOARD=rev2; tools/idf.sh sets it from $HAYSTACK_BOARD).
# Defaults only seed a new sdkconfig, so each board needs its own build directory and sdkconfig.
if(HAYSTACK_BOARD)
    if(NOT EXISTS "${CMAKE_CURRENT_LIST_DIR}/boards/${HAYSTACK_BOARD}.defaults")
        message(FATAL_ERROR "Unknown HAYSTACK_BOARD '${HAYSTACK_BOARD}' (see boards/)")
    endif()
    list(APPEND SDKCONFIG_DEFAULTS "boards/${HAYSTACK_BOARD}.defaults")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

idf_build_set_property(COMPILE_DEFINITIONS "HAYSTACK_OTA_FILE_VERSION=${HAYSTACK_OTA_FILE_VERSION}" APPEND)

project(haystack)

message(STATUS "Haystack firmware ${PROJECT_VER} (OTA file version ${HAYSTACK_OTA_FILE_VERSION})")
