if(BUILD_TARGET STREQUAL "enum_frame_interval_test" OR BUILD_TARGET STREQUAL "all")
    add_executable(enum_frame_interval_test
        ${PROJECT_SOURCE_DIR}/test/sensor/enum_frame_interval_test.c
    )
    set_target_properties(enum_frame_interval_test PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
    )
endif()

add_subdirectory(webRTC)
add_subdirectory(MPP)
add_subdirectory(capability)

if(BUILD_TARGET STREQUAL "gateway_config_test" OR
   BUILD_TARGET STREQUAL "gateway_config_report_test" OR BUILD_TARGET STREQUAL "all")
    add_subdirectory(mediaGateway)
endif()

if(BUILD_TARGET STREQUAL "audio_processing_test" OR
   BUILD_TARGET STREQUAL "audio_processing_duplex_test" OR
   BUILD_TARGET STREQUAL "audio_playback_timing_test" OR
   BUILD_TARGET STREQUAL "audio_processing_replay_test" OR BUILD_TARGET STREQUAL "all")
    add_subdirectory(audioProcessing)
endif()
