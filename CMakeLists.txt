# The following five lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.16)

# Set definitions for Black Magic library
add_definitions(-DENABLE_DEBUG)
add_definitions(-DNO_LIBOPENCM3)
add_definitions(-DENABLE_RTT=1)
# GDB server over USB-CDC, shares the console port
add_definitions(-DENABLE_USB_GDB=1)
# Serial bridge UART0 <-> LP UART
# add_definitions(-DENABLE_UART_SERIAL=1)
add_definitions(-DGPIO_MD_PIN=7)
add_definitions(-DGPIO_IDLE_PIN=8)


include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# "Trim" the build. Include the minimal set of components, main, and anything it depends on.
idf_build_set_property(MINIMAL_BUILD ON)

# Use -DENABLE_BMCLOUD=0 to disable the cloud connection and remove the Cloud tab from the settings page
set(ENABLE_BMCLOUD "1" CACHE STRING "Enable bmcloud connection")
if(ENABLE_BMCLOUD)
    add_definitions(-DENABLE_BMCLOUD=1)
    # nanopb 0.4.9 wipes decode callbacks inside oneofs (GHSA-p24j-vqcp-x988);
    # StreamData.payload.data is one, armed via submsg_callback on a fresh union.
    # Without this the server→device stream payload decodes as 0 bytes.
    add_definitions(-DPB_ENABLE_UNSAFE_DECODE_ONEOF_CALLBACKS=1)
    # main's requirements gate runs in the requirements-discovery pass too, where
    # the plain variable above is invisible: the flag travels as a build property.
    # Must precede project() — that pass runs inside it
    idf_build_set_property(ENABLE_BMCLOUD "${ENABLE_BMCLOUD}")
endif()

# Project name (and therefore binary name) depends on the target chip:
# blackmagic-esp32c5 / blackmagic-esp32c6. IDF_TARGET must be set in the
# environment (CI sets it from the build matrix); fall back to esp32c5.
if(DEFINED ENV{IDF_TARGET})
    project(blackmagic-$ENV{IDF_TARGET})
else()
    project(blackmagic-esp32-c5)
endif()
