if(BUILD_TARGET STREQUAL "ipcamctl" OR BUILD_TARGET STREQUAL "all")
    add_executable(ipcamctl
        ${CMAKE_CURRENT_SOURCE_DIR}/ipcamctl/ipcamctl.c
    )
    target_include_directories(ipcamctl PRIVATE
        ${PROJECT_SOURCE_DIR}/bussiness/common/debugCommand/inc
    )
    set_target_properties(ipcamctl PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
    )
endif()
