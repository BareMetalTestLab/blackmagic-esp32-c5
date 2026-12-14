# Create frontend dist directory if it doesn't exist
set(FRONTEND_DIR "${CMAKE_SOURCE_DIR}/frontend")
file(MAKE_DIRECTORY "${FRONTEND_DIR}/dist")

set(bmcloud_srcs)
set(bmcloud_reqs)
idf_build_get_property(ENABLE_BMCLOUD ENABLE_BMCLOUD)
if(ENABLE_BMCLOUD)
    list(APPEND bmcloud_srcs "network-bmcloud.c" "network-bmcloud-ws.c")
    list(APPEND bmcloud_reqs espressif__esp_websocket_client bmcloud-channel)
endif()

idf_component_register(SRCS
    "network-http-system.c"
    "network-http-settings.c"
    "network-http-target.c"
    ${bmcloud_srcs}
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
    PRIV_REQUIRES esp_wifi esp_https_server esp_http_client espressif__cjson mbedtls nvs_flash esp_driver_uart esp_driver_gpio esp_driver_usb_serial_jtag esp_app_format ${bmcloud_reqs}
    INCLUDE_DIRS "." "${CMAKE_SOURCE_DIR}/frontend/dist")

if(ENABLE_BMCLOUD)
    # Route every stdio write (plain printf incl.) through __wrap__write_r in
    # network-bmcloud-ws.c: the cloud log stream mirrors the console while open
    idf_build_set_property(LINK_OPTIONS "-Wl,--wrap=_write_r" APPEND)
endif()

# Generate frontend header file
set(GENERATED_HEADER "${FRONTEND_DIR}/dist/network-http-page.h")
set(FRONTEND_SOURCES
    "${FRONTEND_DIR}/src/index.html"
    "${FRONTEND_DIR}/src/styles.css"
    "${FRONTEND_DIR}/src/app.js"
    "${FRONTEND_DIR}/build.js"
)

# The embedded settings page drops its Cloud tab in cloud-free builds: the
# stamp turns with the flag, so toggling it re-runs the frontend build
set(FRONTEND_FLAG_STAMP "${CMAKE_CURRENT_BINARY_DIR}/frontend_bmcloud.flag")
file(WRITE "${FRONTEND_FLAG_STAMP}" "ENABLE_BMCLOUD=${ENABLE_BMCLOUD}\n")

# Add custom command to build frontend
add_custom_command(
    OUTPUT ${GENERATED_HEADER}
    COMMAND ${CMAKE_COMMAND} -E env ENABLE_BMCLOUD=${ENABLE_BMCLOUD} ${CMAKE_COMMAND} -E chdir ${FRONTEND_DIR} npm install
    COMMAND ${CMAKE_COMMAND} -E env ENABLE_BMCLOUD=${ENABLE_BMCLOUD} ${CMAKE_COMMAND} -E chdir ${FRONTEND_DIR} npm run build
    DEPENDS ${FRONTEND_SOURCES} ${FRONTEND_FLAG_STAMP}
    COMMENT "Installing npm dependencies and building frontend"
    VERBATIM
)

# Add custom target to ensure header is generated
add_custom_target(generate_frontend_header DEPENDS ${GENERATED_HEADER})

# Ensure frontend header is generated before building this component
add_dependencies(${COMPONENT_LIB} generate_frontend_header)
