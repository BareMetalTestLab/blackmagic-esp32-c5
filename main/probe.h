#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Start the gdb server pump; app_main calls it once after platform_init */
void probe_init(void);
