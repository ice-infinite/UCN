get_filename_component(repo_root "${CMAKE_CURRENT_LIST_DIR}/../../../.." ABSOLUTE)
idf_component_register(SRCS "port_link_check.c" "../ucn_product_uart.c" "../ucn_product_uart_esp32s3.c"
    "${repo_root}/src/core/ucn_checked.c" "${repo_root}/src/core/ucn_owner.c"
    "${repo_root}/src/adapter/ucn_adapter.c"
    INCLUDE_DIRS ".." "${repo_root}/include" "${repo_root}/src"
    PRIV_REQUIRES hal esp_timer)
target_compile_definitions(${COMPONENT_LIB} PRIVATE UCN_PROFILE=2)
target_compile_options(${COMPONENT_LIB} PRIVATE -fstack-usage)
# Preserve the real port/Adapter path in the link check; app_main never drives hardware.
target_link_options(${COMPONENT_LIB} INTERFACE "LINKER:--undefined=ucn_product_uart_esp32s3_poll"
    "LINKER:--undefined=ucn_product_uart_esp32s3_start"
    "LINKER:--undefined=ucn_product_uart_tx_submit" "LINKER:--undefined=ucn_product_uart_tx_cancel")
