#include <stddef.h>
#include <sys/reent.h>
#include <sys/types.h>
#include <unistd.h>

#include "SEGGER_RTT.h"

#ifdef ENABLE_BMCLOUD
#    include "network-bmcloud-ws.h"
#endif

extern ssize_t __real__write_r(struct _reent* r, int fd, const void* data, size_t size);

ssize_t __wrap__write_r(struct _reent* r, int fd, const void* data, size_t size)
{
    if (fd == STDOUT_FILENO || fd == STDERR_FILENO)
    {
        // The console lives on RTT channel 0: no probe attached — the output
        // is dropped, the UART stays silent
        SEGGER_RTT_Write(0, data, size);
#ifdef ENABLE_BMCLOUD
        bmcloud_ws_console_tap(data, size);
#endif
        return size;
    }
    return __real__write_r(r, fd, data, size);
}
