# 独立音频处理库：APM 类型和头文件只对实现可见。
get_filename_component(RKMGW_AUDIO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(RKMGW_APM_ROOT "${RKMGW_AUDIO_ROOT}/thirdparty/webrtc-apm" CACHE PATH "Validated APM SDK root")
if(NOT EXISTS "${RKMGW_APM_ROOT}/lib/libwebrtc-audio-processing-2.so.1" OR
   NOT EXISTS "${RKMGW_APM_ROOT}/inc/webrtc-audio-processing-2/api/audio/audio_processing.h")
    message(FATAL_ERROR "APM 2.1 SDK missing in ${RKMGW_APM_ROOT}; prepare the validated SDK before building audio processing tests")
endif()
if(NOT TARGET rkmgw_apm)
    add_library(rkmgw_apm SHARED IMPORTED GLOBAL)
    set_target_properties(rkmgw_apm PROPERTIES
        IMPORTED_LOCATION "${RKMGW_APM_ROOT}/lib/libwebrtc-audio-processing-2.so.1"
        IMPORTED_SONAME "libwebrtc-audio-processing-2.so.1")
    # 项目最低 CMake 为 3.10；直接设置接口属性以兼容旧版 imported target 行为。
    set_target_properties(rkmgw_apm PROPERTIES
        INTERFACE_INCLUDE_DIRECTORIES "${RKMGW_APM_ROOT}/inc/webrtc-audio-processing-2;${RKMGW_APM_ROOT}/inc"
        INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${RKMGW_APM_ROOT}/inc/webrtc-audio-processing-2;${RKMGW_APM_ROOT}/inc"
        INTERFACE_COMPILE_DEFINITIONS "WEBRTC_POSIX;WEBRTC_LINUX")
endif()
add_library(audio_processing STATIC src/audioProcessing.cpp src/audioProcessor.cpp src/debug/aecDiagnostics.cpp)

# APM维护工程负责线性导出修复；业务工程只核验SDK能力及产物hash，不修改依赖源码。
set(RKMGW_APM_LINEAR_EXPORT_SAFE 0)
if(EXISTS "${RKMGW_APM_ROOT}/linear_export.sha256")
    file(READ "${RKMGW_APM_ROOT}/linear_export.sha256" RKMGW_APM_LINEAR_MANIFEST)
    string(REGEX MATCH "^[a-f0-9]+" RKMGW_APM_LINEAR_EXPECTED "${RKMGW_APM_LINEAR_MANIFEST}")
    file(SHA256 "${RKMGW_APM_ROOT}/lib/libwebrtc-audio-processing-2.so.1" RKMGW_APM_LINEAR_ACTUAL)
    if(RKMGW_APM_LINEAR_EXPECTED STREQUAL RKMGW_APM_LINEAR_ACTUAL)
        set(RKMGW_APM_LINEAR_EXPORT_SAFE 1)
    endif()
endif()
target_compile_definitions(audio_processing PRIVATE RKMGW_APM_LINEAR_EXPORT_SAFE=${RKMGW_APM_LINEAR_EXPORT_SAFE})
target_include_directories(audio_processing
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/inc" "${RKMGW_AUDIO_ROOT}/bussiness/common"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_include_directories(audio_processing SYSTEM PRIVATE "${RKMGW_AUDIO_ROOT}/thirdparty/logger/inc")
target_compile_features(audio_processing PRIVATE cxx_std_17)
target_compile_options(audio_processing PRIVATE -Wall -Wextra -Werror)
target_link_libraries(audio_processing PRIVATE rkmgw_apm pthread ${CMAKE_DL_LIBS})
