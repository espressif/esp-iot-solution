cmake_minimum_required(VERSION 3.22)

list(APPEND EXTRA_COMPONENT_DIRS
     "${CMAKE_CURRENT_LIST_DIR}/../components/esl_product_common"
     "${CMAKE_CURRENT_LIST_DIR}/../components/esl_image_manager"
     "${CMAKE_CURRENT_LIST_DIR}/../../../../../tools/cmake_utilities")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

set(BLE_ESL_SUPPORTED_TARGETS esp32h2 esp32h21 esp32h4 esp32c5 esp32c6 esp32c61 esp32s31)
if(NOT IDF_TARGET IN_LIST BLE_ESL_SUPPORTED_TARGETS)
    list(JOIN BLE_ESL_SUPPORTED_TARGETS ", " supported_targets)
    message(FATAL_ERROR "ble_esl_ap does not support ${IDF_TARGET}. Choose one of ${supported_targets}.")
endif()

project(ble_esl_ap)
