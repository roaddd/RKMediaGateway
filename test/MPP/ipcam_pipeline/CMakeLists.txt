if(BUILD_TARGET STREQUAL "media_frame_source_stats_test" OR BUILD_TARGET STREQUAL "all")
    add_executable(media_frame_source_stats_test
        ${CMAKE_CURRENT_SOURCE_DIR}/src/media_frame_source_stats_test.c
        ${CMAKE_CURRENT_SOURCE_DIR}/src/testLoggerStub.c
        ${PROJECT_SOURCE_DIR}/bussiness/mediaFrameSource/src/mediaFrameSourceStats.c
    )
    target_include_directories(media_frame_source_stats_test PRIVATE
        ${PROJECT_SOURCE_DIR}/bussiness/common
        ${PROJECT_SOURCE_DIR}/bussiness/logger/inc
        ${PROJECT_SOURCE_DIR}/bussiness/mediaFrameSource/inc
    )
    set_target_properties(media_frame_source_stats_test PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
    )
endif()

if(BUILD_TARGET STREQUAL "video_frame_rate_plan_test" OR BUILD_TARGET STREQUAL "all")
    add_executable(video_frame_rate_plan_test
        ${CMAKE_CURRENT_SOURCE_DIR}/src/video_frame_rate_plan_test.c
        ${CMAKE_CURRENT_SOURCE_DIR}/src/testLoggerStub.c
    )
    target_include_directories(video_frame_rate_plan_test PRIVATE
        ${PROJECT_SOURCE_DIR}/bussiness/common
        ${PROJECT_SOURCE_DIR}/bussiness/logger/inc
        ${PROJECT_SOURCE_DIR}/bussiness/videoFrameRate/inc
    )
    target_link_libraries(video_frame_rate_plan_test PRIVATE video_frame_rate)
    set_target_properties(video_frame_rate_plan_test PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
    )
endif()

if(BUILD_TARGET STREQUAL "ipcam_pipeline_integration_test")
    add_executable(ipcam_pipeline_integration_test
        ${CMAKE_CURRENT_SOURCE_DIR}/src/ipcam_pipeline_integration_test.cpp
    )
    target_link_libraries(ipcam_pipeline_integration_test PRIVATE ipcam_core)
    target_enable_webrtc_output(ipcam_pipeline_integration_test)
    set_target_properties(ipcam_pipeline_integration_test PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
    )
endif()

if(BUILD_TARGET STREQUAL "video_pipeline_stats_test" OR BUILD_TARGET STREQUAL "all")
    add_executable(video_pipeline_stats_test
        ${CMAKE_CURRENT_SOURCE_DIR}/src/video_pipeline_stats_test.c
        ${CMAKE_CURRENT_SOURCE_DIR}/src/testLoggerStub.c
        ${PROJECT_SOURCE_DIR}/bussiness/ipcam/src/ipcamVideoPipelineStats.c
    )
    target_include_directories(video_pipeline_stats_test PRIVATE
        ${PROJECT_SOURCE_DIR}/bussiness/common
        ${PROJECT_SOURCE_DIR}/bussiness/logger/inc
        ${PROJECT_SOURCE_DIR}/bussiness/ipcam/inc
    )
    set_target_properties(video_pipeline_stats_test PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
    )
endif()
