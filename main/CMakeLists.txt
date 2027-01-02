# TESLA_REPAIR_REQUIREMENTS_BEGIN
set(TESLA_REPAIR_REQUIRES)
if(CONFIG_TESLA_CONFIG_REPAIR_USB)
    list(APPEND TESLA_REPAIR_REQUIRES esp_driver_uart)
    if(CONFIG_IDF_TARGET_ESP32S3 OR CONFIG_IDF_TARGET_ESP32C3 OR CONFIG_IDF_TARGET_ESP32C6)
        list(APPEND TESLA_REPAIR_REQUIRES esp_driver_usb_serial_jtag)
    endif()
endif()
# TESLA_REPAIR_REQUIREMENTS_END
idf_component_register(
    SRCS
        "main.cpp"
        "net.cpp"
        "board.cpp"
        "ble_client.cpp"
        "nvs_storage.cpp"
        "vehicle_ctrl.cpp"
        "vehicle_commands.cpp"
        "vehicle_telemetry.cpp"
        "vehicle_pairing.cpp"
        "http_server.cpp"
        "http_common.cpp"
        "http_api.cpp"
        "command_exec.cpp"
        "http_status.cpp"
        "http_ota.cpp"
        "http_config.cpp"
        "mcp_server.cpp"
        "provisioning.cpp"
        "diag_log.cpp"
        "diag_crash.cpp"
        "safe_mode.cpp"
        "runtime_admission.cpp"
        "stack_watch.cpp"
        "heap_trend.cpp"
        "heap_supervisor.cpp"
        "config_blob.cpp"
        "ota_update.cpp"
        "ota_transport.cpp"
        "ota_http.cpp"
        "ota_coordinator.cpp"
        "ota_writer.cpp"
        "mqtt_ha.cpp"
        "syslog.cpp"
    INCLUDE_DIRS
        "."
    EMBED_FILES
        "${CMAKE_CURRENT_BINARY_DIR}/index.html.gz"
        "${CMAKE_CURRENT_BINARY_DIR}/setup.html.gz"
    REQUIRES
        ${TESLA_REPAIR_REQUIRES}
        nvs_flash
        esp_wifi
        esp_eth
        esp_event
        esp_netif
        esp_http_server
        esp_app_format
        app_update
        esp-tls
        http_parser
        mbedtls
        bt
        lwip
        esp_driver_gpio
        esp_driver_spi
        esp_driver_uart
        esp_driver_usb_serial_jtag
        esp_timer
        bootloader_support
        espcoredump
)

# TESLA_REPAIR_SOURCES_BEGIN
if(CONFIG_TESLA_CONFIG_REPAIR_USB)
    target_sources(${COMPONENT_LIB} PRIVATE
        "config_repair.cpp"
        "config_repair_console.cpp"
    )
endif()
# TESLA_REPAIR_SOURCES_END

# ── Warning policy for THIS component only ──
# main/logic/ was never the exposed half: it is compiled by the host mock build with
# -Wall -Wextra -Werror and covered by test/test_logic.cpp. main/*.cpp was — it is where every
# shipped crash actually happened, and it carried no warning contract of its own.
#
#   -Werror=return-type    a function that falls off its end returns garbage; on a bool health
#                          check that reads as "healthy" and silently changes behaviour.
#   -Werror=unused-result  nvs_storage.hpp's setters are [[nodiscard]]. A dropped NVS write is
#                          SILENT (a full partition, worn flash), and this firmware persists the
#                          things it cannot rebuild — the private key, the VIN, the safe-mode boot
#                          counter. `save_str(...)` on its own still compiles and still lies; what
#                          [[nodiscard]] buys is that the ignored result is a BUILD error, which it
#                          only is if this warning class is fatal.
#
# The managed tesla-ble component still needs the root-level -Wno-error=format compatibility
# downgrade. Re-arm -Werror=format privately here so new mismatches in repository-owned firmware
# sources cannot hide behind that third-party exception. The four-target build is the proof across
# Xtensa and RISC-V ABI differences.
#
# PRIVATE on ${COMPONENT_LIB} rather than a CONFIG_COMPILER_* key in sdkconfig.defaults, for two
# independent reasons: a Kconfig key is global, so it would hold ESP-IDF itself and the managed
# components (tesla-ble, mdns, mqtt) to a contract that is not ours to demand and that breaks on
# any bump; and editing sdkconfig.defaults triggers a full four-target IDF reconfigure and rebuild
# (authoritative CI builds also disable ccache, so every object is rebuilt from scratch).
target_compile_options(${COMPONENT_LIB} PRIVATE
    -std=gnu++17
    -Werror=format
    -Werror=return-type
    -Werror=unused-result
)

# Size-optimize the OTA implementation, MQTT bridge, HTTP/MCP/config handlers, and first-time
# provisioning to fit the signed C6 app in its slot. Every other project unit keeps -Og.
# The effective-build gate admits only this exact list, owner and ordered -Og -Os vector;
# stack reports and independent byte rebuilds still apply.
set_source_files_properties(
    "http_ota.cpp"
    "ota_update.cpp"
    "ota_transport.cpp"
    "ota_http.cpp"
    "ota_coordinator.cpp"
    "ota_writer.cpp"
    PROPERTIES COMPILE_OPTIONS "-Os"
)
if(NOT CONFIG_TESLA_CONFIG_REPAIR_USB)
    set_source_files_properties(
        "mqtt_ha.cpp"
        "syslog.cpp"
        "diag_crash.cpp"
        "net.cpp"
        "http_config.cpp"
        "http_status.cpp"
        "http_api.cpp"
        "http_server.cpp"
        "http_common.cpp"
        "config_blob.cpp"
        "mcp_server.cpp"
        "provisioning.cpp"
        PROPERTIES COMPILE_OPTIONS "-Os"
    )
endif()

# Assemble + pre-compress the web UI at build time. The sources are split for edit
# locality — www/index.html (markup with inline markers), www/style.css, www/app.js —
# and inline_assets.cmake splices them back into the ONE self-contained page the device
# serves. The bounded Python helper blanks whole-line CSS/JavaScript documentation and trims
# leading CSS/JavaScript indentation. Markup, line endings and code tokens are kept.
# Shipping the page pre-gzipped saves flash space and transfer bytes.
# Regenerated when an input or generator changes, so the served page never goes stale
# (the UI changes with each flash/OTA). The EMBED_FILES path above points at the final
# artifact; the symbols are _binary_index_html_gz_{start,end} (see handle_index in
# http_status.cpp).
add_custom_command(
    OUTPUT  "${CMAKE_CURRENT_BINARY_DIR}/index_inlined.html"
    COMMAND ${CMAKE_COMMAND}
            -DHTML=${CMAKE_CURRENT_SOURCE_DIR}/www/index.html
            -DCSS=${CMAKE_CURRENT_SOURCE_DIR}/www/style.css
            -DJS=${CMAKE_CURRENT_SOURCE_DIR}/www/app.js
            -DOUT=${CMAKE_CURRENT_BINARY_DIR}/index_inlined.html
            -DPYTHON=${PYTHON}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/www/inline_assets.cmake
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/www/index.html"
            "${CMAKE_CURRENT_SOURCE_DIR}/www/style.css"
            "${CMAKE_CURRENT_SOURCE_DIR}/www/app.js"
            "${CMAKE_CURRENT_SOURCE_DIR}/www/inline_assets.cmake"
            "${CMAKE_CURRENT_SOURCE_DIR}/www/prune_css_comments.py"
    COMMENT "Inlining web UI assets (index.html + style.css + app.js)"
    VERBATIM)
add_custom_command(
    OUTPUT  "${CMAKE_CURRENT_BINARY_DIR}/index.html.gz"
    COMMAND /usr/bin/gzip -9 -n -c "${CMAKE_CURRENT_BINARY_DIR}/index_inlined.html"
            > "${CMAKE_CURRENT_BINARY_DIR}/index.html.gz"
    DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/index_inlined.html"
    COMMENT "Gzipping web UI (index_inlined.html -> index.html.gz)"
    VERBATIM)
add_custom_target(gen_index_gz DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/index.html.gz")
add_dependencies(${COMPONENT_LIB} gen_index_gz)

# Pre-compress the captive-portal setup page the same way. It's a static source (no asset
# splicing), so just gzip main/www/setup.html at build time and serve it with
# Content-Encoding: gzip (see form_get in provisioning.cpp). ~3.6 KB saved on the wire and
# in flash. Symbols: _binary_setup_html_gz_{start,end}.
add_custom_command(
    OUTPUT  "${CMAKE_CURRENT_BINARY_DIR}/setup.html.gz"
    COMMAND /usr/bin/gzip -9 -n -c "${CMAKE_CURRENT_SOURCE_DIR}/www/setup.html"
            > "${CMAKE_CURRENT_BINARY_DIR}/setup.html.gz"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/www/setup.html"
    COMMENT "Gzipping setup portal (www/setup.html -> setup.html.gz)"
    VERBATIM)
add_custom_target(gen_setup_gz DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/setup.html.gz")
add_dependencies(${COMPONENT_LIB} gen_setup_gz)
