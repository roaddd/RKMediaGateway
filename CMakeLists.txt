cmake_minimum_required(VERSION 3.10)
project(RKIPCam VERSION 1.0 LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT DEFINED BUILD_TARGET)
    set(BUILD_TARGET "all")
endif()

# Keep the required runtime configuration next to generated executables.
configure_file(${PROJECT_SOURCE_DIR}/main/ipcam.toml
               ${CMAKE_BINARY_DIR}/ipcam.toml COPYONLY)

include_directories(${PROJECT_SOURCE_DIR}/bussiness/v4l2Capture/inc)
include_directories(${PROJECT_SOURCE_DIR}/capability/inc)
include_directories(${PROJECT_SOURCE_DIR}/bussiness/audioCapture/inc)
include_directories(${PROJECT_SOURCE_DIR}/bussiness/audioDecoder/inc)
include_directories(${PROJECT_SOURCE_DIR}/bussiness/audioPlayback/inc)
include_directories(${PROJECT_SOURCE_DIR}/bussiness/audioTalkback/inc)
include_directories(${PROJECT_SOURCE_DIR}/bussiness/audioFrameSource/inc)
include_directories(${PROJECT_SOURCE_DIR}/bussiness/audioEncoder/inc)
include_directories(${PROJECT_SOURCE_DIR}/bussiness/mppEncoder/inc)
include_directories(${PROJECT_SOURCE_DIR}/bussiness/imageProcess/inc)
include_directories(${PROJECT_SOURCE_DIR}/bussiness/mediaCore/inc)
include_directories(${PROJECT_SOURCE_DIR}/bussiness/record/inc)
include_directories(${PROJECT_SOURCE_DIR}/bussiness/ipcam/inc)
include_directories(${PROJECT_SOURCE_DIR}/bussiness/ipcam/src)
include_directories(${PROJECT_SOURCE_DIR}/bussiness/ipcamConfig/inc)
include_directories(${PROJECT_SOURCE_DIR}/bussiness/videoFrameRate/inc)
include_directories(${PROJECT_SOURCE_DIR}/bussiness/ipcam/src/debug/inc)
include_directories(${PROJECT_SOURCE_DIR}/bussiness/mediaFrameSource/inc)
include_directories(${PROJECT_SOURCE_DIR}/bussiness/mediaOutput/inc)
include_directories(${PROJECT_SOURCE_DIR}/bussiness/mediaOutput/src/webRTC/inc)
include_directories(${PROJECT_SOURCE_DIR}/bussiness/mediaOutput/src/webRTC/src)
include_directories(${PROJECT_SOURCE_DIR}/bussiness/mediaOutput/src/webRTC/src/core)
include_directories(${PROJECT_SOURCE_DIR}/bussiness/mediaOutput/src/webRTC/src/dataChannel)
include_directories(${PROJECT_SOURCE_DIR}/bussiness/mediaOutput/src/webRTC/src/debug)
include_directories(${PROJECT_SOURCE_DIR}/bussiness/mediaOutput/src/webRTC/src/signaling)
include_directories(${PROJECT_SOURCE_DIR}/bussiness/ispController/inc)
include_directories(${PROJECT_SOURCE_DIR}/bussiness/systemDebug/inc)
include_directories(SYSTEM ${PROJECT_SOURCE_DIR}/thirdparty/logger/inc)
include_directories(${PROJECT_SOURCE_DIR}/bussiness/common)
include_directories(${PROJECT_SOURCE_DIR}/bussiness/common/defValue/inc)
include_directories(${PROJECT_SOURCE_DIR}/bussiness/common/util/inc)
include_directories(${PROJECT_SOURCE_DIR}/bussiness/common/threadMessageQueue/inc)
include_directories(${PROJECT_SOURCE_DIR}/bussiness/common/debugCommand/inc)
include_directories(${PROJECT_SOURCE_DIR}/communication/websocket/inc)
include_directories(SYSTEM ${PROJECT_SOURCE_DIR}/thirdparty/mpp/inc)
include_directories(SYSTEM ${PROJECT_SOURCE_DIR}/thirdparty/rtmp/inc)
include_directories(SYSTEM ${PROJECT_SOURCE_DIR}/thirdparty/osip/inc)

set(THIRDPARTY_MPP_LIB_DIR ${PROJECT_SOURCE_DIR}/thirdparty/mpp/lib)
set(THIRDPARTY_RTMP_ROOT ${PROJECT_SOURCE_DIR}/thirdparty/rtmp)
set(THIRDPARTY_RTMP_INC_DIR ${THIRDPARTY_RTMP_ROOT}/inc)
set(THIRDPARTY_RTMP_LIB_DIR ${THIRDPARTY_RTMP_ROOT}/lib)
set(THIRDPARTY_RTSP_DIR "${PROJECT_SOURCE_DIR}/thirdparty/rtspServer")
set(THIRDPARTY_LOGGER_LIB_DIR ${PROJECT_SOURCE_DIR}/thirdparty/logger/lib)
set(RTSP_SERVER_SOURCE_DIR "" CACHE PATH
    "Optional RTSP server source tree; empty uses the staged RTSP dependency")
# 默认使用依赖目录中配套的头文件和库，联调时可显式指定源码目录。
if(RTSP_SERVER_SOURCE_DIR)
    if(NOT EXISTS "${RTSP_SERVER_SOURCE_DIR}/CMakeLists.txt")
        message(FATAL_ERROR "Set RTSP_SERVER_SOURCE_DIR to the managed-lifecycle RTSP server source")
    endif()
    # 同一交叉工具链下使用网关已携带的 logger，允许独立构建显式覆盖。
    if(CMAKE_CROSSCOMPILING AND NOT RTSP_LOGGER_LIBRARY AND NOT RTSP_USE_LOGGER_SOURCE)
        set(RTSP_LOGGER_LIBRARY "${THIRDPARTY_LOGGER_LIB_DIR}/liblogger.so" CACHE FILEPATH
            "Logger library for the source-built RTSP target" FORCE)
    endif()
    add_subdirectory("${RTSP_SERVER_SOURCE_DIR}" "${CMAKE_BINARY_DIR}/rtsp-server" EXCLUDE_FROM_ALL)
else()
    add_library(rtsp_server SHARED IMPORTED)
    set_target_properties(rtsp_server PROPERTIES
        IMPORTED_LOCATION "${THIRDPARTY_RTSP_DIR}/lib/librtsp_server.so"
        INTERFACE_INCLUDE_DIRECTORIES "${THIRDPARTY_RTSP_DIR}/inc"
    )
endif()
set(THIRDPARTY_EXOSIP_ROOT ${PROJECT_SOURCE_DIR}/thirdparty/exosip)
set(THIRDPARTY_EXOSIP_INC_DIR ${THIRDPARTY_EXOSIP_ROOT}/inc)
set(THIRDPARTY_EXOSIP_LIB_DIR ${THIRDPARTY_EXOSIP_ROOT}/lib)
set(THIRDPARTY_OSIP_ROOT ${PROJECT_SOURCE_DIR}/thirdparty/osip)
set(THIRDPARTY_OSIP_LIB_DIR ${THIRDPARTY_OSIP_ROOT}/lib)
set(THIRDPARTY_OPENSSL_ROOT ${PROJECT_SOURCE_DIR}/thirdparty/openssl)
set(THIRDPARTY_OPENSSL_INC_DIR ${THIRDPARTY_OPENSSL_ROOT}/inc)
set(THIRDPARTY_OPENSSL_LIB_DIR ${THIRDPARTY_OPENSSL_ROOT}/lib)
set(THIRDPARTY_RKAIQ_ROOT ${PROJECT_SOURCE_DIR}/thirdparty/rkaiq)
set(THIRDPARTY_RKAIQ_LIB_DIR ${THIRDPARTY_RKAIQ_ROOT}/lib)
set(THIRDPARTY_DATACHANNEL_ROOT ${PROJECT_SOURCE_DIR}/thirdparty/datachannel)
set(THIRDPARTY_DATACHANNEL_INC_DIR ${THIRDPARTY_DATACHANNEL_ROOT}/inc)
set(THIRDPARTY_DATACHANNEL_LIB ${THIRDPARTY_DATACHANNEL_ROOT}/lib/libdatachannel.so.0.24.5)
set(THIRDPARTY_OPUS_ROOT ${PROJECT_SOURCE_DIR}/thirdparty/opus)
set(THIRDPARTY_OPUS_LIB ${THIRDPARTY_OPUS_ROOT}/lib/libopus.a)
set(THIRDPARTY_FDK_AAC_ROOT ${PROJECT_SOURCE_DIR}/thirdparty/fdk-aac)
set(THIRDPARTY_FDK_AAC_INC_DIR ${THIRDPARTY_FDK_AAC_ROOT}/inc)
set(THIRDPARTY_FDK_AAC_LIB ${THIRDPARTY_FDK_AAC_ROOT}/lib/libfdk-aac.a)
set(EXOSIP_COMPAT_INCLUDE_DIR ${CMAKE_BINARY_DIR}/generated/exosip_include)
set(OPENSSL_COMPAT_INCLUDE_DIR ${CMAKE_BINARY_DIR}/generated/openssl_include)

file(MAKE_DIRECTORY ${EXOSIP_COMPAT_INCLUDE_DIR}/eXosip2)
file(COPY ${THIRDPARTY_EXOSIP_INC_DIR}/ DESTINATION ${EXOSIP_COMPAT_INCLUDE_DIR}/eXosip2 FILES_MATCHING PATTERN "*.h")
file(MAKE_DIRECTORY ${OPENSSL_COMPAT_INCLUDE_DIR}/openssl)
file(COPY ${THIRDPARTY_OPENSSL_INC_DIR}/ DESTINATION ${OPENSSL_COMPAT_INCLUDE_DIR}/openssl FILES_MATCHING PATTERN "*.h")

include_directories(${EXOSIP_COMPAT_INCLUDE_DIR})
include_directories(${OPENSSL_COMPAT_INCLUDE_DIR})
link_directories(${THIRDPARTY_MPP_LIB_DIR})
link_directories(${THIRDPARTY_RTMP_LIB_DIR})
link_directories(${THIRDPARTY_LOGGER_LIB_DIR})
link_directories(${THIRDPARTY_EXOSIP_LIB_DIR})
link_directories(${THIRDPARTY_OSIP_LIB_DIR})
link_directories(${THIRDPARTY_OPENSSL_LIB_DIR})
link_directories(${THIRDPARTY_RKAIQ_LIB_DIR})
include_directories(SYSTEM ${THIRDPARTY_DATACHANNEL_INC_DIR})

file(GLOB V4L2_CAPTURE_SRC ${PROJECT_SOURCE_DIR}/bussiness/v4l2Capture/src/*.c)
file(GLOB AUDIO_CAPTURE_SRC ${PROJECT_SOURCE_DIR}/bussiness/audioCapture/src/*.c)
file(GLOB_RECURSE AUDIO_DECODER_SRC ${PROJECT_SOURCE_DIR}/bussiness/audioDecoder/src/*.cpp)
file(GLOB AUDIO_PLAYBACK_SRC ${PROJECT_SOURCE_DIR}/bussiness/audioPlayback/src/*.cpp)
file(GLOB AUDIO_TALKBACK_SRC ${PROJECT_SOURCE_DIR}/bussiness/audioTalkback/src/*.cpp)
file(GLOB AUDIO_FRAME_SOURCE_SRC ${PROJECT_SOURCE_DIR}/bussiness/audioFrameSource/src/*.c)
file(GLOB_RECURSE AUDIO_ENCODER_C_SRC ${PROJECT_SOURCE_DIR}/bussiness/audioEncoder/src/*.c)
file(GLOB_RECURSE AUDIO_ENCODER_CPP_SRC ${PROJECT_SOURCE_DIR}/bussiness/audioEncoder/src/*.cpp)
set(AUDIO_ENCODER_SRC ${AUDIO_ENCODER_C_SRC} ${AUDIO_ENCODER_CPP_SRC})
file(GLOB MPP_ENCODER_SRC ${PROJECT_SOURCE_DIR}/bussiness/mppEncoder/src/*.c)
file(GLOB MEDIA_CORE_SRC ${PROJECT_SOURCE_DIR}/bussiness/mediaCore/src/*.c)
set(MEDIA_HEVC_SRC ${PROJECT_SOURCE_DIR}/bussiness/mediaCore/src/mediaHevc.c)
file(GLOB IPCAM_SRC ${PROJECT_SOURCE_DIR}/bussiness/ipcam/src/*.c)
file(GLOB IPCAM_CONFIG_SRC ${PROJECT_SOURCE_DIR}/bussiness/ipcamConfig/src/*.c)
file(GLOB IPCAM_DEBUG_SRC ${PROJECT_SOURCE_DIR}/bussiness/ipcam/src/debug/src/*.c)
set(IPCAM_SRC ${IPCAM_SRC} ${IPCAM_CONFIG_SRC})
file(GLOB MEDIA_FRAME_SOURCE_SRC ${PROJECT_SOURCE_DIR}/bussiness/mediaFrameSource/src/*.c)
file(GLOB_RECURSE MEDIA_OUTPUT_C_SRC ${PROJECT_SOURCE_DIR}/bussiness/mediaOutput/src/*.c)
file(GLOB_RECURSE MEDIA_OUTPUT_CPP_SRC ${PROJECT_SOURCE_DIR}/bussiness/mediaOutput/src/*.cpp)
file(GLOB_RECURSE WEBSOCKET_SRC ${PROJECT_SOURCE_DIR}/communication/websocket/*.cpp)
set(MEDIA_OUTPUT_SRC ${MEDIA_OUTPUT_C_SRC} ${MEDIA_OUTPUT_CPP_SRC} ${WEBSOCKET_SRC})
file(GLOB ISP_CONTROLLER_SRC ${PROJECT_SOURCE_DIR}/bussiness/ispController/src/*.c)
file(GLOB DEF_VALUE_SRC ${PROJECT_SOURCE_DIR}/bussiness/common/defValue/src/*.cpp)
file(GLOB UTIL_SRC ${PROJECT_SOURCE_DIR}/bussiness/common/util/src/*.c)
file(GLOB THREAD_MESSAGE_QUEUE_SRC ${PROJECT_SOURCE_DIR}/bussiness/common/threadMessageQueue/src/*.c)
file(GLOB debug_command_SRC ${PROJECT_SOURCE_DIR}/bussiness/common/debugCommand/src/*.c)
file(GLOB SYSTEM_DEBUG_SRC ${PROJECT_SOURCE_DIR}/bussiness/systemDebug/src/*.c)

add_subdirectory(capability)
add_subdirectory(bussiness/videoFrameRate)

option(ENABLE_RTMP "Build RTMP output support" ON)
option(ENABLE_RKAIQ "Build RKAIQ/ISP lifecycle support" ON)
option(ENABLE_RGA_OSD "Build RGA OSD when the target librga SDK is available" ON)
option(ENABLE_IPCAM_WEB "Build the embedded IPC Web management service when libevent is available" ON)
set(RKAIQ_ISP_HW_VERSION "V21" CACHE STRING "RKAIQ ISP hardware version: V20 or V21")
set(RTMP_ROOT "${THIRDPARTY_RTMP_ROOT}" CACHE PATH "Root path of librtmp installation")

function(target_enable_webrtc_output target_name)
    if(NOT EXISTS ${THIRDPARTY_DATACHANNEL_LIB})
        message(FATAL_ERROR "libdatachannel not found: ${THIRDPARTY_DATACHANNEL_LIB}")
    endif()
    target_include_directories(${target_name} SYSTEM PRIVATE ${THIRDPARTY_DATACHANNEL_INC_DIR})
    target_compile_definitions(${target_name} PRIVATE
        RTC_ENABLE_MEDIA=1
        RTC_ENABLE_WEBSOCKET=1
    )
    target_link_libraries(${target_name} PRIVATE ${THIRDPARTY_DATACHANNEL_LIB})
    set_target_properties(${target_name} PROPERTIES
        BUILD_RPATH ${THIRDPARTY_DATACHANNEL_ROOT}/lib
        INSTALL_RPATH ${THIRDPARTY_DATACHANNEL_ROOT}/lib
    )
endfunction()

# Link the bundled RK3568 libopus statically so deployment does not depend on libopus.so.
function(target_enable_opus_codec target_name)
    if(NOT EXISTS ${THIRDPARTY_OPUS_LIB})
        message(FATAL_ERROR "libopus not found: ${THIRDPARTY_OPUS_LIB}")
    endif()
    target_include_directories(${target_name} SYSTEM PRIVATE ${THIRDPARTY_OPUS_ROOT}/inc)
    target_link_libraries(${target_name} PRIVATE ${THIRDPARTY_OPUS_LIB})
endfunction()

# Link the bundled RK3568 FDK-AAC library statically so CMake does not search the target sysroot.
function(target_enable_fdk_aac_encoder target_name)
    if(NOT EXISTS ${THIRDPARTY_FDK_AAC_INC_DIR}/aacenc_lib.h)
        message(FATAL_ERROR
            "FDK-AAC encoder header not found: ${THIRDPARTY_FDK_AAC_INC_DIR}/aacenc_lib.h")
    endif()
    if(NOT EXISTS ${THIRDPARTY_FDK_AAC_LIB})
        message(FATAL_ERROR "FDK-AAC static library not found: ${THIRDPARTY_FDK_AAC_LIB}")
    endif()
    target_include_directories(${target_name} SYSTEM PRIVATE ${THIRDPARTY_FDK_AAC_INC_DIR})
    target_link_libraries(${target_name} PRIVATE ${THIRDPARTY_FDK_AAC_LIB})
endfunction()

# ALSA is a required capability for every target that compiles audio input or output modules.
# Fail at configure time instead of producing a binary that can only reject audio at runtime.
function(target_link_alsa_audio target_name)
    if(NOT ALSA_INCLUDE_DIR OR NOT ALSA_LIBRARY)
        message(FATAL_ERROR
            "ALSA development files are required for ${target_name}: "
            "install alsa-lib headers/library or provide ALSA_INCLUDE_DIR and ALSA_LIBRARY")
    endif()
    target_include_directories(${target_name} PRIVATE ${ALSA_INCLUDE_DIR})
    target_link_libraries(${target_name} PRIVATE ${ALSA_LIBRARY})
endfunction()

if(ENABLE_RKAIQ)
    if(RKAIQ_ISP_HW_VERSION STREQUAL "V20")
        add_definitions(-DISP_HW_V20=1)
    elseif(RKAIQ_ISP_HW_VERSION STREQUAL "V21")
        add_definitions(-DISP_HW_V21=1)
    else()
        message(FATAL_ERROR "RKAIQ_ISP_HW_VERSION must be V20 or V21")
    endif()
    include_directories(SYSTEM
        ${THIRDPARTY_RKAIQ_ROOT}/inc
        ${THIRDPARTY_RKAIQ_ROOT}/inc/uAPI2
        ${THIRDPARTY_RKAIQ_ROOT}/inc/uAPI
        ${THIRDPARTY_RKAIQ_ROOT}/inc/common
        ${THIRDPARTY_RKAIQ_ROOT}/inc/algos
        ${THIRDPARTY_RKAIQ_ROOT}/inc/iq_parser
        ${THIRDPARTY_RKAIQ_ROOT}/inc/iq_parser_v2
        ${THIRDPARTY_RKAIQ_ROOT}/inc/xcore
    )
    if(EXISTS ${THIRDPARTY_RKAIQ_LIB_DIR}/librkaiq.so)
        message(STATUS "RKAIQ ISP support enabled")
    else()
        message(WARNING "ENABLE_RKAIQ=ON but ${THIRDPARTY_RKAIQ_LIB_DIR}/librkaiq.so is missing")
    endif()
endif()

find_path(ALSA_INCLUDE_DIR NAMES alsa/asoundlib.h)
find_library(ALSA_LIBRARY NAMES asound)
if(ALSA_INCLUDE_DIR AND ALSA_LIBRARY)
    message(STATUS "ALSA audio input/output dependency found")
endif()

if(BUILD_TARGET STREQUAL "audio_pipeline_test" OR BUILD_TARGET STREQUAL "all")
    add_executable(audio_pipeline_test
        ${PROJECT_SOURCE_DIR}/main/main_audio_pipeline_test.cpp
        ${MEDIA_CORE_SRC}
        ${AUDIO_CAPTURE_SRC}
        ${AUDIO_FRAME_SOURCE_SRC}
        ${AUDIO_ENCODER_SRC}
        ${UTIL_SRC}
    )
    target_link_libraries(audio_pipeline_test PRIVATE logger pthread m)
    target_link_alsa_audio(audio_pipeline_test)
    target_enable_opus_codec(audio_pipeline_test)
    target_enable_fdk_aac_encoder(audio_pipeline_test)
    set_target_properties(audio_pipeline_test PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
    )
endif()

if(BUILD_TARGET STREQUAL "audio_multi_encoder_test" OR BUILD_TARGET STREQUAL "all")
    add_executable(audio_multi_encoder_test
        ${PROJECT_SOURCE_DIR}/main/main_audio_multi_encoder_test.cpp
        ${MEDIA_CORE_SRC}
        ${AUDIO_CAPTURE_SRC}
        ${AUDIO_FRAME_SOURCE_SRC}
        ${AUDIO_ENCODER_SRC}
        ${UTIL_SRC}
    )
    target_link_libraries(audio_multi_encoder_test PRIVATE logger pthread m)
    target_link_alsa_audio(audio_multi_encoder_test)
    target_enable_opus_codec(audio_multi_encoder_test)
    target_enable_fdk_aac_encoder(audio_multi_encoder_test)
endif()

if(ENABLE_RTMP)
    set(LIBRTMP_COMPAT_INCLUDE_DIR ${CMAKE_BINARY_DIR}/generated/rtmp_include)
    unset(LIBRTMP_INCLUDE_DIR CACHE)
    unset(LIBRTMP_LIBRARY CACHE)

    if(EXISTS ${THIRDPARTY_RTMP_INC_DIR}/rtmp.h)
        set(LIBRTMP_INCLUDE_DIR ${THIRDPARTY_RTMP_INC_DIR})
    endif()

    if(EXISTS ${THIRDPARTY_RTMP_LIB_DIR}/librtmp.so)
        set(LIBRTMP_LIBRARY ${THIRDPARTY_RTMP_LIB_DIR}/librtmp.so)
    elseif(EXISTS ${THIRDPARTY_RTMP_LIB_DIR}/librtmp.a)
        set(LIBRTMP_LIBRARY ${THIRDPARTY_RTMP_LIB_DIR}/librtmp.a)
    else()
        set(_RTMP_INCLUDE_HINTS)
        set(_RTMP_LIBRARY_HINTS)
        if(RTMP_ROOT)
            list(APPEND _RTMP_INCLUDE_HINTS
                ${RTMP_ROOT}/include
                ${RTMP_ROOT}/inc
                ${RTMP_ROOT}
            )
            list(APPEND _RTMP_LIBRARY_HINTS
                ${RTMP_ROOT}/lib
                ${RTMP_ROOT}/lib64
                ${RTMP_ROOT}
            )
        endif()

        find_path(LIBRTMP_INCLUDE_DIR
            NAMES rtmp.h librtmp/rtmp.h
            HINTS ${_RTMP_INCLUDE_HINTS}
        )
        find_library(LIBRTMP_LIBRARY
            NAMES rtmp librtmp
            HINTS ${_RTMP_LIBRARY_HINTS}
        )
    endif()

    if(LIBRTMP_INCLUDE_DIR)
        file(MAKE_DIRECTORY ${LIBRTMP_COMPAT_INCLUDE_DIR}/librtmp)
        file(COPY
            ${LIBRTMP_INCLUDE_DIR}/rtmp.h
            ${LIBRTMP_INCLUDE_DIR}/amf.h
            ${LIBRTMP_INCLUDE_DIR}/http.h
            ${LIBRTMP_INCLUDE_DIR}/log.h
            DESTINATION ${LIBRTMP_COMPAT_INCLUDE_DIR}/librtmp
        )
    endif()
endif()

if(BUILD_TARGET STREQUAL "v4l2_test" OR BUILD_TARGET STREQUAL "all")
    add_executable(v4l2_test
        ${PROJECT_SOURCE_DIR}/main/main_v4l2Capture_test.cpp
        ${V4L2_CAPTURE_SRC}
    )
    target_link_libraries(v4l2_test PRIVATE logger pthread m)
    set_target_properties(v4l2_test PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
    )
endif()

if(BUILD_TARGET STREQUAL "audio_capture_test" OR BUILD_TARGET STREQUAL "all")
    add_executable(audio_capture_test
        ${PROJECT_SOURCE_DIR}/main/main_audio_capture_test.cpp
        ${AUDIO_CAPTURE_SRC}
    )
    target_link_libraries(audio_capture_test PRIVATE logger pthread m)
    target_link_alsa_audio(audio_capture_test)
    set_target_properties(audio_capture_test PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
    )
endif()

if(BUILD_TARGET STREQUAL "audio_playback_test" OR BUILD_TARGET STREQUAL "all")
    add_executable(audio_playback_test
        ${PROJECT_SOURCE_DIR}/main/main_audio_playback_test.cpp
        ${AUDIO_PLAYBACK_SRC}
    )
    target_link_libraries(audio_playback_test PRIVATE logger pthread m)
    target_link_alsa_audio(audio_playback_test)
    set_target_properties(audio_playback_test PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
    )
endif()

if(BUILD_TARGET STREQUAL "audio_decoder_test" OR BUILD_TARGET STREQUAL "all")
    add_executable(audio_decoder_test
        ${PROJECT_SOURCE_DIR}/main/main_audio_decoder_test.cpp
        ${AUDIO_DECODER_SRC}
        ${AUDIO_PLAYBACK_SRC}
    )
    target_link_libraries(audio_decoder_test PRIVATE logger pthread m)
    target_link_alsa_audio(audio_decoder_test)
    target_enable_opus_codec(audio_decoder_test)
    set_target_properties(audio_decoder_test PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
    )
endif()

if(BUILD_TARGET STREQUAL "video0_fps_test" OR BUILD_TARGET STREQUAL "all")
    add_executable(video0_fps_test
        ${PROJECT_SOURCE_DIR}/main/main_video0_fps_test.cpp
    )
    target_link_libraries(video0_fps_test PRIVATE logger pthread m)
    set_target_properties(video0_fps_test PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
    )
endif()

if(BUILD_TARGET STREQUAL "mpp_test" OR BUILD_TARGET STREQUAL "all")
    add_executable(mpp_test
        ${PROJECT_SOURCE_DIR}/main/main_mpp_h264_test.cpp
        ${V4L2_CAPTURE_SRC}
        ${MPP_ENCODER_SRC}
        ${MEDIA_HEVC_SRC}
    )
    target_link_libraries(mpp_test PRIVATE rockchip_mpp logger pthread m)
    set_target_properties(mpp_test PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
    )
endif()

set(IPCAM_CORE_SRC
    ${PROJECT_SOURCE_DIR}/bussiness/imageProcess/src/imageProcess.c
    ${PROJECT_SOURCE_DIR}/bussiness/imageProcess/src/jpegEncoder.c
    bussiness/record/src/record.c
    bussiness/record/src/recordStorage.c
    bussiness/record/src/fmp4Muxer.c
    ${V4L2_CAPTURE_SRC}
    ${AUDIO_CAPTURE_SRC}
    ${AUDIO_FRAME_SOURCE_SRC}
    ${AUDIO_DECODER_SRC}
    ${AUDIO_PLAYBACK_SRC}
    ${AUDIO_TALKBACK_SRC}
    ${AUDIO_ENCODER_SRC}
    ${MPP_ENCODER_SRC}
    ${MEDIA_CORE_SRC}
    ${MEDIA_FRAME_SOURCE_SRC}
    ${ISP_CONTROLLER_SRC}
    ${DEF_VALUE_SRC}
    ${UTIL_SRC}
    ${THREAD_MESSAGE_QUEUE_SRC}
    ${debug_command_SRC}
    ${SYSTEM_DEBUG_SRC}
    ${MEDIA_OUTPUT_SRC}
    ${IPCAM_SRC}
    ${IPCAM_DEBUG_SRC}
)

if(BUILD_TARGET STREQUAL "rk_ipcam" OR
   BUILD_TARGET STREQUAL "dual_output_test" OR
   BUILD_TARGET STREQUAL "ipcam_pipeline_integration_test" OR
   BUILD_TARGET STREQUAL "all")
    add_library(ipcam_core STATIC
        ${IPCAM_CORE_SRC}
    )
    if(ENABLE_RGA_OSD)
        find_path(RKMEDIA_RGA_INCLUDE_DIR NAMES im2d.h PATH_SUFFIXES rga)
        find_library(RKMEDIA_RGA_LIBRARY NAMES rga)
        if(RKMEDIA_RGA_INCLUDE_DIR AND RKMEDIA_RGA_LIBRARY)
            target_sources(ipcam_core PRIVATE
                ${PROJECT_SOURCE_DIR}/bussiness/imageProcess/src/osdOverlay.c
                ${PROJECT_SOURCE_DIR}/bussiness/imageProcess/src/osdRga.c)
            target_compile_definitions(ipcam_core PRIVATE IMAGE_PROCESS_RGA=1)
            target_include_directories(ipcam_core SYSTEM PRIVATE ${RKMEDIA_RGA_INCLUDE_DIR})
            target_link_libraries(ipcam_core PUBLIC ${RKMEDIA_RGA_LIBRARY})
        else()
            message(STATUS "librga SDK not found; setOsd enable=1 will report unsupported")
        endif()
    endif()
    target_link_libraries(ipcam_core PUBLIC media_capability video_frame_rate rockchip_mpp rtsp_server eXosip2 osip2 osipparser2 ssl crypto logger pthread m)
    target_enable_webrtc_output(ipcam_core)
    target_enable_opus_codec(ipcam_core)
    if(ENABLE_RKAIQ)
        target_compile_definitions(ipcam_core PUBLIC ENABLE_RKAIQ=1)
        target_link_libraries(ipcam_core PUBLIC rkaiq)
    endif()
    if(ENABLE_RTMP)
        target_compile_definitions(ipcam_core PUBLIC ENABLE_RTMP_OUTPUT=1)
        if(LIBRTMP_INCLUDE_DIR AND LIBRTMP_LIBRARY)
            target_include_directories(ipcam_core SYSTEM PRIVATE ${LIBRTMP_INCLUDE_DIR} ${LIBRTMP_COMPAT_INCLUDE_DIR})
            target_link_libraries(ipcam_core PUBLIC ${LIBRTMP_LIBRARY})
            target_compile_definitions(ipcam_core PUBLIC ENABLE_RTMP_LIBRTMP=1)
        else()
            message(WARNING "ENABLE_RTMP=ON but librtmp not found; building without real RTMP transport")
        endif()
    endif()
    target_link_alsa_audio(ipcam_core)
    target_enable_fdk_aac_encoder(ipcam_core)

    if(BUILD_TARGET STREQUAL "rk_ipcam" OR BUILD_TARGET STREQUAL "all")
        add_executable(rk_ipcam
            ${PROJECT_SOURCE_DIR}/main/main_ipcam.cpp
        )
        target_link_libraries(rk_ipcam PRIVATE ipcam_core)
        target_enable_webrtc_output(rk_ipcam)
        if(ENABLE_IPCAM_WEB)
            find_path(IPCAM_LIBEVENT_INCLUDE_DIR event2/http.h)
            find_library(IPCAM_LIBEVENT_LIBRARY NAMES event)
            if(IPCAM_LIBEVENT_INCLUDE_DIR AND IPCAM_LIBEVENT_LIBRARY)
                target_sources(rk_ipcam PRIVATE communication/web/src/ipcamWeb.cpp)
                target_include_directories(rk_ipcam PRIVATE ${PROJECT_SOURCE_DIR}/communication/web/inc)
                target_include_directories(rk_ipcam SYSTEM PRIVATE ${IPCAM_LIBEVENT_INCLUDE_DIR})
                target_link_libraries(rk_ipcam PRIVATE ${IPCAM_LIBEVENT_LIBRARY})
                target_compile_definitions(rk_ipcam PRIVATE IPCAM_WEB_ENABLED=1)

                # 从仓库的静态资源目录生成板端应用目录下的 web/。
                set(IPCAM_WEB_SOURCE_DIR "${PROJECT_SOURCE_DIR}/thirdparty/web")
                set(IPCAM_WEB_OUTPUT_DIR "${CMAKE_BINARY_DIR}/web")
                file(MAKE_DIRECTORY "${IPCAM_WEB_OUTPUT_DIR}")
                foreach(asset index.html style.css app.js device-management.js keyframe-worker.js)
                    configure_file("${IPCAM_WEB_SOURCE_DIR}/${asset}"
                                   "${IPCAM_WEB_OUTPUT_DIR}/${asset}" COPYONLY)
                endforeach()
            else()
                message(WARNING "libevent headers or library unavailable in the sysroot; IPC Web management is disabled")
            endif()
        endif()
        set_target_properties(rk_ipcam PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
        )
    endif()

    if(BUILD_TARGET STREQUAL "dual_output_test" OR BUILD_TARGET STREQUAL "all")
        add_executable(dual_output_test
            ${PROJECT_SOURCE_DIR}/main/main_dual_output_test.cpp
        )
        target_link_libraries(dual_output_test PRIVATE ipcam_core)
        target_enable_webrtc_output(dual_output_test)
        set_target_properties(dual_output_test PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
        )
    endif()
endif()

message(STATUS "BUILD_TARGET=${BUILD_TARGET}")
message(STATUS "ENABLE_RTMP=${ENABLE_RTMP}")
message(STATUS "ENABLE_RKAIQ=${ENABLE_RKAIQ}")
message(STATUS "RKAIQ_ISP_HW_VERSION=${RKAIQ_ISP_HW_VERSION}")
message(STATUS "ALSA_INCLUDE_DIR=${ALSA_INCLUDE_DIR}")
message(STATUS "ALSA_LIBRARY=${ALSA_LIBRARY}")
message(STATUS "THIRDPARTY_FDK_AAC_INC_DIR=${THIRDPARTY_FDK_AAC_INC_DIR}")
message(STATUS "THIRDPARTY_FDK_AAC_LIB=${THIRDPARTY_FDK_AAC_LIB}")
message(STATUS "LIBRTMP_INCLUDE_DIR=${LIBRTMP_INCLUDE_DIR}")
message(STATUS "LIBRTMP_LIBRARY=${LIBRTMP_LIBRARY}")
message(STATUS "EXOSIP_COMPAT_INCLUDE_DIR=${EXOSIP_COMPAT_INCLUDE_DIR}")
message(STATUS "OPENSSL_COMPAT_INCLUDE_DIR=${OPENSSL_COMPAT_INCLUDE_DIR}")
message(STATUS "CMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE}")
message(STATUS "C compiler=${CMAKE_C_COMPILER}")

add_subdirectory(tool)
add_subdirectory(test)
