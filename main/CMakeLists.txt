# Create frontend dist directory if it doesn't exist
set(FRONTEND_DIR "${CMAKE_SOURCE_DIR}/frontend")
file(MAKE_DIRECTORY "${FRONTEND_DIR}/dist")

idf_component_register(SRCS
    "network-http-system.c"
    "network-http-settings.c"
    "network-http-target.c"
    "network-bmcloud.c"
    "network-bmcloud-ws.c"
    "just_flasher.c"
    "lp_uart.c"
    "probe.c"
    "network.c"
    "main.c"
    "network-http.c"
    "network-gdb.c"
    "network-rtt.c"
    "network-lp_uart.c"
    "usb_serial-gdb.c"
    "uart1-rtt.c"
    "uart0-lp_uart.c"
    "nvs.c"
    "nvs-config.c"
    PRIV_REQUIRES esp_wifi esp_https_server esp_http_client espressif__esp_websocket_client espressif__cjson bmcloud-channel mbedtls nvs_flash esp_driver_uart esp_driver_gpio esp_driver_usb_serial_jtag esp_app_format
    INCLUDE_DIRS "." "${CMAKE_SOURCE_DIR}/frontend/dist")

# Route every stdio write (plain printf incl.) through __wrap__write_r in
# network-bmcloud-ws.c: the cloud log stream mirrors the console while open
idf_build_set_property(LINK_OPTIONS "-Wl,--wrap=_write_r" APPEND)

# Generate frontend header file
set(GENERATED_HEADER "${FRONTEND_DIR}/dist/network-http-page.h")
set(FRONTEND_SOURCES
    "${FRONTEND_DIR}/src/index.html"
    "${FRONTEND_DIR}/src/styles.css"
    "${FRONTEND_DIR}/src/app.js"
    "${FRONTEND_DIR}/build.js"
)

# Add custom command to build frontend
add_custom_command(
    OUTPUT ${GENERATED_HEADER}
    COMMAND ${CMAKE_COMMAND} -E chdir ${FRONTEND_DIR} npm install
    COMMAND ${CMAKE_COMMAND} -E chdir ${FRONTEND_DIR} npm run build
    DEPENDS ${FRONTEND_SOURCES}
    COMMENT "Installing npm dependencies and building frontend"
    VERBATIM
)

# Add custom target to ensure header is generated
add_custom_target(generate_frontend_header DEPENDS ${GENERATED_HEADER})

# Ensure frontend header is generated before building this component
add_dependencies(${COMPONENT_LIB} generate_frontend_header)
