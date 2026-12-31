#pragma once
#include <stdbool.h>
#include <stddef.h>

/* Streaming writer for the stand's own firmware update — the spare OTA slot.
 * One session at a time: begin refuses while another update is running, so
 * the web and cloud callers fence each other through this module. A handle is
 * consumed by end/abort and must not be used afterwards. */

typedef struct selfupdate selfupdate_t;

/* Claim the slot and open the OTA write; NULL with *error set when another
 * update is running or the size does not fit the slot */
selfupdate_t* selfupdate_begin(size_t image_size, const char** error);

/* Stream image bytes in order; logs progress in 10% steps */
bool selfupdate_write(selfupdate_t* su, const void* data, size_t len, const char** error);

/* Finish: validate the image, flip the boot partition, release the slot.
 * false leaves the running firmware and the boot order untouched */
bool selfupdate_end(selfupdate_t* su, const char** error);

/* Abandon the session; NULL is a no-op */
void selfupdate_abort(selfupdate_t* su);
