# Injected through supported board build.cmake_extra_args. The real CMake
# project() call precedes IDF dependency resolution, so patch at directory end.
include_guard(GLOBAL)
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR AND NOT CMAKE_PROJECT_NAME STREQUAL "bootloader")
  # ESP-IDF reads this after project() to populate esp_app_desc. Deployed
  # boards require the original identity when validating an OTA image.
  set(CMAKE_PROJECT_NAME "test3_waterfall")
  function(rf_apply_resolved_hosted_patches)
    set(helper "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/sdk_hosted_patches.py")
    set(hosted "${CMAKE_SOURCE_DIR}/managed_components/espressif__esp_hosted")
    if(NOT EXISTS "${hosted}/idf_component.yml")
      message(FATAL_ERROR "Resolved esp_hosted source missing before SDK patch")
    endif()
    if(NOT PYTHON)
      message(FATAL_ERROR "SDK patch requires IDF's configured Python interpreter")
    endif()
    execute_process(COMMAND "${PYTHON}" "${helper}" --hosted-root "${hosted}" --apply
                    RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error)
    message(STATUS "${output}")
    if(NOT result EQUAL 0)
      message(FATAL_ERROR "Hosted SDK correction failed: ${error}")
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
                 "${helper}"
                 "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/patches/esp_hosted-2.12.13-sdio-bus-handoff.patch")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
                 "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/patches/esp_hosted-2.12.13-sdio-rx-retry.patch")
  endfunction()
  cmake_language(DEFER ID rf_hosted_sdk_patches CALL rf_apply_resolved_hosted_patches)
endif()
