# 可独立运行配置测试，不链接 MPP、ALSA 或云端网络库。
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    cmake_minimum_required(VERSION 3.10)
    project(IpCamConfigTests LANGUAGES C CXX)
    set(CMAKE_C_STANDARD 11)
    set(CMAKE_CXX_STANDARD 17)
endif()
get_filename_component(RKMGW_CONFIG_TEST_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
enable_testing()

add_executable(ipcam_config_test
    ipcam_config_test.cpp
    ${RKMGW_CONFIG_TEST_ROOT}/bussiness/common/defValue/src/defValue.cpp
    ${RKMGW_CONFIG_TEST_ROOT}/bussiness/ipcam/src/ipcamConfig.c
    ${RKMGW_CONFIG_TEST_ROOT}/bussiness/ipcam/src/ipcamWebRtcProfile.c
    testLogger.c
)
set(RKMGW_CONFIG_TEST_INCLUDES
    ${RKMGW_CONFIG_TEST_ROOT}/bussiness/common
    ${RKMGW_CONFIG_TEST_ROOT}/bussiness/common/defValue/inc
    ${RKMGW_CONFIG_TEST_ROOT}/bussiness/common/threadMessageQueue/inc
    ${RKMGW_CONFIG_TEST_ROOT}/bussiness/ipcam/inc
    ${RKMGW_CONFIG_TEST_ROOT}/bussiness/ipcam/src
    ${RKMGW_CONFIG_TEST_ROOT}/bussiness/ipcam/src/debug/inc
    ${RKMGW_CONFIG_TEST_ROOT}/capability/inc
    ${RKMGW_CONFIG_TEST_ROOT}/thirdparty/mpp/inc
    ${RKMGW_CONFIG_TEST_ROOT}/thirdparty/logger/inc)
foreach(module IN ITEMS v4l2Capture audioCapture audioFrameSource audioDecoder
        audioPlayback audioTalkback audioEncoder mppEncoder mediaCore mediaFrameSource
        mediaOutput ispController videoFrameRate)
    list(APPEND RKMGW_CONFIG_TEST_INCLUDES "${RKMGW_CONFIG_TEST_ROOT}/bussiness/${module}/inc")
endforeach()
target_include_directories(ipcam_config_test PRIVATE ${RKMGW_CONFIG_TEST_INCLUDES})
set_target_properties(ipcam_config_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME ipcam_config_binding_regression
    COMMAND ipcam_config_test "${RKMGW_CONFIG_TEST_ROOT}/main/media_gateway.toml")

add_executable(ipcam_config_report_test
    ipcam_config_report_test.cpp
    ${RKMGW_CONFIG_TEST_ROOT}/bussiness/common/defValue/src/defValue.cpp
    ${RKMGW_CONFIG_TEST_ROOT}/bussiness/ipcam/src/ipcamConfig.c
    ${RKMGW_CONFIG_TEST_ROOT}/bussiness/ipcam/src/ipcamWebRtcProfile.c
    ${RKMGW_CONFIG_TEST_ROOT}/bussiness/ipcam/src/debug/src/ipcamConfigReport.c
    testLogger.c
)
target_include_directories(ipcam_config_report_test PRIVATE ${RKMGW_CONFIG_TEST_INCLUDES})
if(MINGW)
    # 旧版 MinGW 的系统 CRT 使用非 C99 截断语义，测试时启用标准 snprintf。
    target_compile_definitions(ipcam_config_test PRIVATE __USE_MINGW_ANSI_STDIO=1)
    target_compile_definitions(ipcam_config_report_test PRIVATE __USE_MINGW_ANSI_STDIO=1)
endif()
set_target_properties(ipcam_config_report_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME ipcam_config_readable_report
    COMMAND ipcam_config_report_test "${RKMGW_CONFIG_TEST_ROOT}/main/media_gateway.toml")
