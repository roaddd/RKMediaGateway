# 独立录放 + AEC 验证，只依赖 ALSA、APM 和真实采集播放模块，不依赖网关协议库。
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    cmake_minimum_required(VERSION 3.10)
    project(AudioDuplexValidation LANGUAGES C CXX)
    set(CMAKE_C_STANDARD 11)
    set(CMAKE_CXX_STANDARD 17)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
endif()
get_filename_component(RKMGW_DUPLEX_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../.." ABSOLUTE)
if(NOT TARGET audio_processing)
    add_subdirectory("${RKMGW_DUPLEX_ROOT}/bussiness/audioProcessing" "${CMAKE_CURRENT_BINARY_DIR}/audioProcessing")
endif()
find_path(ALSA_INCLUDE_DIR NAMES alsa/asoundlib.h)
find_library(ALSA_LIBRARY NAMES asound)
if(NOT ALSA_INCLUDE_DIR OR NOT ALSA_LIBRARY)
    message(FATAL_ERROR "Audio duplex validation requires ALSA headers and libasound")
endif()

add_library(audio_duplex_playback STATIC
    "${RKMGW_DUPLEX_ROOT}/bussiness/audioPlayback/src/audioPlayback.cpp")
target_include_directories(audio_duplex_playback PUBLIC
    "${RKMGW_DUPLEX_ROOT}/bussiness/audioPlayback/inc"
    "${RKMGW_DUPLEX_ROOT}/bussiness/common")
target_include_directories(audio_duplex_playback SYSTEM PRIVATE
    "${ALSA_INCLUDE_DIR}" "${RKMGW_DUPLEX_ROOT}/thirdparty/logger/inc")
target_compile_options(audio_duplex_playback PRIVATE -Wall -Wextra -Werror)
target_link_libraries(audio_duplex_playback PUBLIC "${ALSA_LIBRARY}")

add_executable(audio_processing_duplex_test main.cpp duplexOptions.cpp duplexRecorder.cpp duplexDiagnostics.cpp duplexMonitor.cpp duplexSession.cpp
    "${RKMGW_DUPLEX_ROOT}/bussiness/audioCapture/src/audioCapture.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../audio_processing_test_logger.cpp")
target_include_directories(audio_processing_duplex_test PRIVATE
    "${RKMGW_DUPLEX_ROOT}/bussiness/audioCapture/inc")
target_include_directories(audio_processing_duplex_test SYSTEM PRIVATE "${ALSA_INCLUDE_DIR}")
target_link_libraries(audio_processing_duplex_test PRIVATE audio_processing)

add_executable(audio_playback_timing_test playback_timing_test.cpp
    "${CMAKE_CURRENT_SOURCE_DIR}/../audio_processing_test_logger.cpp")
foreach(test_target audio_processing_duplex_test audio_playback_timing_test)
    target_compile_features(${test_target} PRIVATE cxx_std_17)
    target_compile_options(${test_target} PRIVATE -Wall -Wextra -Werror)
    target_include_directories(${test_target} SYSTEM PRIVATE "${RKMGW_DUPLEX_ROOT}/thirdparty/logger/inc")
    target_link_libraries(${test_target} PRIVATE audio_duplex_playback pthread m)
    set_target_properties(${test_target} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
endforeach()

enable_testing()
add_test(NAME audio_playback_timing_null COMMAND audio_playback_timing_test)
find_package(PythonInterp 3 QUIET)
if(PYTHONINTERP_FOUND)
    add_test(NAME audio_duplex_cli_contract COMMAND "${PYTHON_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/test_cli.py" "$<TARGET_FILE:audio_processing_duplex_test>")
    add_test(NAME audio_diagnostics_analysis_contract COMMAND "${PYTHON_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/test_diagnostics_analysis.py")
endif()
# 交叉编译时只生成程序，不能在 x86 服务器直接执行 ARM64 的 ctest。
