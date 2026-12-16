# ESP-IDF wrapper around the third_party/rtt submodule (SEGGER RTT): upstream
# ships no IDF component of its own, so its runtime sources are registered here.
# SEGGER's include chain requires a SEGGER_RTT_Conf.h to exist; ours is an
# empty stub, the actual values live in the compile definitions below.
set(RTT_DIR ${CMAKE_SOURCE_DIR}/third_party/rtt)

idf_component_register(
    SRCS
        ${RTT_DIR}/RTT/SEGGER_RTT.c
        ${RTT_DIR}/RTT/SEGGER_RTT_printf.c
    INCLUDE_DIRS "${RTT_DIR}/Config"
)

# Public: the control block layout in SEGGER_RTT.h depends on these — every
# TU including the header must see the same values
target_compile_definitions(${COMPONENT_LIB} PUBLIC
    SEGGER_RTT_MAX_NUM_UP_BUFFERS=1
    SEGGER_RTT_MAX_NUM_DOWN_BUFFERS=1
    BUFFER_SIZE_UP=4096
    BUFFER_SIZE_DOWN=64
)

target_include_directories(${COMPONENT_LIB} PUBLIC ${RTT_DIR}/RTT)

