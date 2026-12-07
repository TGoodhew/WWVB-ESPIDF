# For more information about build system see
# https://docs.espressif.com/projects/esp-idf/en/latest/api-guides/build-system.html
# The following five lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.16)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# Make lwIP's SNTP client compensate for network delay (RFC 4330 clock offset). ESP-IDF leaves
# SNTP_COMP_ROUNDTRIP at lwIP's default of 0 with no Kconfig option, so system time ends up behind
# UTC by the one-way delay to the NTP server (about 10 ms measured against a GPS PPS), and the WWVB
# seconds are late by the same amount.
idf_build_set_property(COMPILE_DEFINITIONS "SNTP_COMP_ROUNDTRIP=1" APPEND)

project(WWVB-ESPIDF)