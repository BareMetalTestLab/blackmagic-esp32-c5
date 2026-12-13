#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <target.h>

#define FLASHER_DEFAULT_BASE_ADDR 0x08000000 // default ARM Cortex-M flash base

typedef enum
{
    ProbeOk = 0,
    ProbeErrBusy,     // another flash operation holds the target
    ProbeErrNoTarget, // scan found no target device
    ProbeErrAttach,   // failed to attach to the target
    ProbeErrHalt,     // failed to halt the target
    ProbeErrErase,    // flash erase failed
    ProbeErrWrite,    // flash write failed
    ProbeErrRead,     // flash read failed
} ProbeError;

/* Start the gdb server pump; app_main calls it once after platform_init */
void probe_init(void);

/* Take exclusive ownership of the target and prepare it for an operation:
 * gdb-glue reset handshake, SWD/JTAG scan, attach. halt leaves the target
 * halted for flashing; otherwise it is resumed right away and the session
 * becomes the RTT stream — the gdb pump polls it via s_straem,
 * and a flashing begin fails fast for the whole duration.
 * lock_wait_ms bounds the wait while another operation is running.
 * On any error the target is already released, probe_target_abort() is not needed. */
ProbeError probe_target_begin(bool use_swd, bool halt, uint32_t lock_wait_ms);

/* Erase length bytes at addr, length == 0 erases the whole main flash bank */
ProbeError probe_target_erase(uint32_t addr, size_t length);

/* Write a firmware chunk, can be called repeatedly for streaming */
ProbeError probe_target_write(uint32_t addr, const void* data, size_t length);

/* Read length bytes at addr into buffer */
ProbeError probe_target_read(uint32_t addr, void* buffer, size_t length);

/* Total size of the target's main flash bank regions */
size_t probe_target_flash_size(void);

/* Flush buffered writes so flash reads see the committed image */
ProbeError probe_target_complete(void);

/* Finish the operation: flush writes, reset and resume the target, release it */
ProbeError probe_target_end(void);

/* Abort the held session — after a failure, or to end the RTT stream: detach
 * from the target and release it, safe to call twice */
void probe_target_abort(void);

/* Short human-readable error text, fits both HTTP responses and cloud job reports */
const char* probe_target_err_str(ProbeError err);
