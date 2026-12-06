#pragma once
#include <stdint.h>
#include <stddef.h>

/**
 * Start GDB server
 */
void usb_serial_gdb_server_init(void);

/**
 * Checks if someone is connected to the GDB server
 * @return bool
 */
bool usb_serial_gdb_connected(void);

/**
 * Send data
 * @param buffer data
 * @param size data size
 */
void usb_serial_gdb_send(uint8_t* buffer, size_t size);
