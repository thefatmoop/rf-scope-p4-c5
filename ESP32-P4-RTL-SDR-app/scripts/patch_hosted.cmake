# Run after project(), once IDF has resolved managed components. Keep the local
# lifecycle correction reproducible if the component manager restores a file.
set(hosted_root "${CMAKE_CURRENT_LIST_DIR}/../managed_components/espressif__esp_hosted")
set(rpc_file "${hosted_root}/host/drivers/rpc/wrap/rpc_wrap.c")
file(READ "${rpc_file}" rpc_source)
if(NOT rpc_source MATCHES "static volatile bool softap_started")
  string(REPLACE "static volatile bool netif_connected = false;"
    "static volatile bool netif_connected = false;\nstatic volatile bool softap_started = false;"
    rpc_source "${rpc_source}")
  string(REPLACE "\tstatic bool softap_started = false;\n" "" rpc_source "${rpc_source}")
  string(REPLACE "\tnetif_connected = false;\n\treturn rpc_slaveif_start();"
    "\tnetif_connected = false;\n\t/* AP STOP may be discarded with the old transport. */\n\tsoftap_started = false;\n\treturn rpc_slaveif_start();"
    rpc_source "${rpc_source}")
endif()
if(NOT rpc_source MATCHES "rf_hosted_lifecycle_fix_version")
  string(REPLACE "static volatile bool softap_started = false;"
    "static volatile bool softap_started = false;\nint rf_hosted_lifecycle_fix_version(void);\nint rf_hosted_lifecycle_fix_version(void) { return 1; }"
    rpc_source "${rpc_source}")
endif()
if(NOT rpc_source MATCHES "softap_started = false;[\n\r\t ]*return rpc_slaveif_start")
  message(FATAL_ERROR "ESP-Hosted lifecycle patch no longer matches; review the dependency before building")
endif()
file(READ "${rpc_file}" previous_rpc_source)
if(NOT rpc_source STREQUAL previous_rpc_source)
  file(WRITE "${rpc_file}" "${rpc_source}")
endif()
