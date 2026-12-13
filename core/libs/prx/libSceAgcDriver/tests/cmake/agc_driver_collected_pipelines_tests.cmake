if(BUILD_TESTING)
    add_test(NAME agc_driver_collected_pipelines_skipped COMMAND agc_driver_collected_pipelines_tests --collect)
    set_tests_properties(agc_driver_collected_pipelines_skipped PROPERTIES ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1;APS5_NO_PIPELINE_JOURNAL=1;APS5_COLLECT_PIPELINES=1;__GL_SHADER_DISK_CACHE=0" SKIP_RETURN_CODE 77 TIMEOUT 60 WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
            FAIL_REGULAR_EXPRESSION "SYNC-HAZARD-|VUID-|was not found but was requested by env var VK_INSTANCE_LAYERS")
    if(WIN32)
        set_tests_properties(agc_driver_collected_pipelines_skipped PROPERTIES ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<TARGET_FILE_DIR:libc>")
    endif()
endif()
