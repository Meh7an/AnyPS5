if(BUILD_TESTING)
    set_tests_properties(agc_driver_storage_cache_budget agc_driver_storage_cache_entries PROPERTIES TIMEOUT 30)
    set_property(TEST agc_driver_storage_cache_budget APPEND PROPERTY ENVIRONMENT "APS5_NO_IMAGE_SLABS=1")
    add_test(NAME agc_driver_storage_cache_budget_slabs COMMAND agc_driver_storage_cache_budget_tests --budget-only)
    set_tests_properties(agc_driver_storage_cache_budget_slabs PROPERTIES
            ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1" SKIP_RETURN_CODE 77 TIMEOUT 30 WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    if(WIN32)
        set_tests_properties(agc_driver_storage_cache_budget_slabs PROPERTIES ENVIRONMENT_MODIFICATION
                "PATH=path_list_prepend:$<TARGET_FILE_DIR:libc>")
    endif()
    add_test(NAME agc_driver_storage_cache_retained_batch COMMAND agc_driver_storage_cache_budget_tests --retained-batch)
    set_tests_properties(agc_driver_storage_cache_retained_batch PROPERTIES ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1" SKIP_RETURN_CODE 77 TIMEOUT 30 WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    add_test(NAME agc_driver_storage_cache_evict_window COMMAND agc_driver_storage_cache_budget_tests --evict-window)
    add_test(NAME agc_driver_storage_cache_evict_lru COMMAND agc_driver_storage_cache_budget_tests --evict-lru)
    set_tests_properties(agc_driver_storage_cache_evict_window agc_driver_storage_cache_evict_lru PROPERTIES ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1" SKIP_RETURN_CODE 77 TIMEOUT 60 WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    add_test(NAME agc_driver_storage_cache_stalled_release COMMAND agc_driver_storage_cache_budget_tests --stalled)
    add_test(NAME agc_driver_storage_cache_stalled_release_unset COMMAND agc_driver_storage_cache_budget_tests --stalled-unset)
    set_tests_properties(agc_driver_storage_cache_stalled_release agc_driver_storage_cache_stalled_release_unset PROPERTIES ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1;APS5_NO_IMAGE_SLABS=1" SKIP_RETURN_CODE 77 TIMEOUT 30 WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    add_test(NAME agc_driver_storage_cache_pending_ranges COMMAND agc_driver_storage_cache_entries_tests --pending-ranges)
    set_tests_properties(agc_driver_storage_cache_pending_ranges PROPERTIES ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1" TIMEOUT 30 WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}" PASS_REGULAR_EXPRESSION "pending range log tests passed")
    add_test(NAME agc_driver_storage_cache_entries_unlimited COMMAND agc_driver_storage_cache_entries_tests --unlimited)
    set_tests_properties(agc_driver_storage_cache_entries_unlimited PROPERTIES ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1" SKIP_RETURN_CODE 77 TIMEOUT 30 WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        FAIL_REGULAR_EXPRESSION "\\[storage-churn\\]")
    add_test(NAME agc_driver_storage_cache_entries_churn COMMAND agc_driver_storage_cache_entries_tests --churn)
    set_tests_properties(agc_driver_storage_cache_entries_churn PROPERTIES ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1" SKIP_RETURN_CODE 77 TIMEOUT 60 WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        PASS_REGULAR_EXPRESSION "\\[storage-churn\\] \\(cumulative\\) storage images created 8 \\([0-9.]+ GiB\\), 0 of them \\([0-9.]+ GiB\\) inside image table resolution over 0 table passes; evicted by reason: budget 0 \\([0-9.]+ GiB\\); entry cap 4 \\([0-9.]+ GiB\\); reclaim 0 \\([0-9.]+ GiB\\); replaced 0 \\([0-9.]+ GiB\\); re-created after an eviction, by the reason of that eviction: budget 0 \\([0-9.]+ GiB\\); entry cap 2 \\([0-9.]+ GiB\\); reclaim 0 \\([0-9.]+ GiB\\); replaced 0 \\([0-9.]+ GiB\\); gap in table passes between the eviction and the re-creation: 0 2, 1 0, 2-3 0, 4-15 0, 16\\+ 0; evicted and not yet re-created 2 .*\\[storage-churn\\] \\(cumulative\\) storage images created by the call that made them: sampled from storage 0 \\([0-9.]+ GiB budget, [0-9.]+ GiB guest\\); storage read-only 0 \\([0-9.]+ GiB budget, [0-9.]+ GiB guest\\); storage written 8 \\([0-9.]+ GiB budget, [0-9.]+ GiB guest\\); other 0 \\([0-9.]+ GiB budget, [0-9.]+ GiB guest\\); evicted with no pending GPU results \\(clean\\) 0 \\([0-9.]+ GiB\\), with pending results \\(dirty\\) 4 .*\\[storage-churn\\] \\(cumulative\\) distinct storage surfaces 6 \\([0-9.]+ MiB budget bytes\\): ever written by a shader 6 \\([0-9.]+ MiB\\); never written, read through sampling or storage reads 0 \\([0-9.]+ MiB\\), of them only sampled from storage 0 \\([0-9.]+ MiB\\); made by other calls only 0 "
        FAIL_REGULAR_EXPRESSION "entry limit test failed")
    add_test(NAME agc_driver_storage_cache_entries_churn_other COMMAND agc_driver_storage_cache_entries_tests --churn-other)
    set_tests_properties(agc_driver_storage_cache_entries_churn_other PROPERTIES ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1" SKIP_RETURN_CODE 77 TIMEOUT 60 WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        PASS_REGULAR_EXPRESSION "\\[storage-churn\\] \\(cumulative\\) storage images created 5 \\([0-9.]+ GiB\\), 0 of them \\([0-9.]+ GiB\\) inside image table resolution over 0 table passes; evicted by reason: budget 0 \\([0-9.]+ GiB\\); entry cap 1 \\([0-9.]+ GiB\\); reclaim 0 \\([0-9.]+ GiB\\); replaced 0 \\([0-9.]+ GiB\\); re-created after an eviction, by the reason of that eviction: budget 0 \\([0-9.]+ GiB\\); entry cap 0 .*\\[storage-churn\\] \\(cumulative\\) storage images created by the call that made them: sampled from storage 0 \\([0-9.]+ GiB budget, [0-9.]+ GiB guest\\); storage read-only 0 \\([0-9.]+ GiB budget, [0-9.]+ GiB guest\\); storage written 4 \\([0-9.]+ GiB budget, [0-9.]+ GiB guest\\); other 1 \\([0-9.]+ GiB budget, [0-9.]+ GiB guest\\); evicted with no pending GPU results \\(clean\\) 1 \\([0-9.]+ GiB\\), with pending results \\(dirty\\) 0 .*\\[storage-churn\\] \\(cumulative\\) distinct storage surfaces 5 \\([0-9.]+ MiB budget bytes\\): ever written by a shader 4 \\([0-9.]+ MiB\\); never written, read through sampling or storage reads 0 \\([0-9.]+ MiB\\), of them only sampled from storage 0 \\([0-9.]+ MiB\\); made by other calls only 1 "
        FAIL_REGULAR_EXPRESSION "entry limit test failed")
    add_test(NAME agc_driver_storage_cache_entries_profile COMMAND agc_driver_storage_cache_entries_tests --profile)
    set_tests_properties(agc_driver_storage_cache_entries_profile PROPERTIES ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1" SKIP_RETURN_CODE 77 TIMEOUT 60 WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        PASS_REGULAR_EXPRESSION "write-backs by reason .count/MiB.: .*entry cap 2/.*evictions by reason .count/MiB flushed.: .*entry cap 2/"
        FAIL_REGULAR_EXPRESSION "entry limit test failed")
    add_test(NAME agc_driver_storage_cache_entries_in_use COMMAND agc_driver_storage_cache_entries_tests --in-use)
    add_test(NAME agc_driver_storage_cache_entries_in_use_budget COMMAND agc_driver_storage_cache_entries_tests --in-use-budget)
    set_tests_properties(agc_driver_storage_cache_entries_in_use agc_driver_storage_cache_entries_in_use_budget PROPERTIES ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1" SKIP_RETURN_CODE 77 TIMEOUT 30 WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    if(WIN32)
        set_tests_properties(agc_driver_storage_cache_retained_batch agc_driver_storage_cache_evict_window agc_driver_storage_cache_evict_lru agc_driver_storage_cache_stalled_release agc_driver_storage_cache_stalled_release_unset agc_driver_storage_cache_pending_ranges agc_driver_storage_cache_entries_unlimited agc_driver_storage_cache_entries_profile agc_driver_storage_cache_entries_churn agc_driver_storage_cache_entries_churn_other agc_driver_storage_cache_entries_in_use agc_driver_storage_cache_entries_in_use_budget PROPERTIES ENVIRONMENT_MODIFICATION
            "PATH=path_list_prepend:$<TARGET_FILE_DIR:libc>")
    endif()
endif()
