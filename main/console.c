#include <stddef.h>
#include <string.h>
#include <sys/reent.h>
#include <sys/types.h>
#include <unistd.h>

#include "console.h"

#include <esp_heap_caps.h>
#include <esp_system.h>
#include "SEGGER_RTT.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#ifdef ENABLE_BMCLOUD
#    include "network-bmcloud-ws.h"
#endif

extern ssize_t __real__write_r(struct _reent* r, int fd, const void* data, size_t size);
extern ssize_t __real__read_r(struct _reent* r, int fd, void* buf, size_t size);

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

/* Non-blocking stdin over the RTT down buffer, like getchar() in rhs:
 * one byte when the host typed one, 0 when the buffer is empty. The CLI
 * task polls; a blocking read would starve everything else on this port. */
ssize_t __wrap__read_r(struct _reent* r, int fd, void* buf, size_t size)
{
    if (fd == STDIN_FILENO)
    {
        int c = SEGGER_RTT_GetKey();
        if (c < 0)
            return 0;
        *(char*) buf = (char) c;
        return 1;
    }
    return __real__read_r(r, fd, buf, size);
}

/* --- A minimal line CLI over the RTT console --- */

#define CLI_LINE_MAX 64

typedef struct
{
    const char* name;
    void (*handler)(const char* args);
} cli_command_t;

static void cli_free(const char* args)
{
    (void) args;
    heap_caps_print_heap_info(MALLOC_CAP_INTERNAL);
    printf("free_heap: %u\nmin_free_heap: %u\nlargest_free_block: %u\n",
           (unsigned) esp_get_free_heap_size(),
           (unsigned) esp_get_minimum_free_heap_size(),
           (unsigned) heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
}

static void cli_help(const char* args);
static const cli_command_t cli_commands[] = {
    {"free", cli_free},
    {"help", cli_help},
};
#define CLI_COMMANDS_COUNT (sizeof(cli_commands) / sizeof(cli_commands[0]))

static void cli_help(const char* args)
{
    (void) args;
    for (size_t i = 0; i < CLI_COMMANDS_COUNT; i++)
        printf("%s\n", cli_commands[i].name);
}

/* Echo the typed line back: RTT viewers show input only with this */
static void cli_execute(char* line)
{
    char* sp = strchr(line, ' ');
    if (sp)
        *sp = '\0';

    for (size_t i = 0; i < CLI_COMMANDS_COUNT; i++)
        if (strcmp(line, cli_commands[i].name) == 0)
        {
            printf("\n");
            cli_commands[i].handler(sp ? sp + 1 : "");
            printf("\n");
            return;
        }
    printf("\nUnknown command, try 'help'\n");
}

static void cli_task(void* pvParameters)
{
    (void) pvParameters;
    char    line[CLI_LINE_MAX];
    size_t  len = 0;
    uint8_t c;

    printf("\nconsole ready, 'help' lists the commands\n");
    for (;;)
    {
        if (read(STDIN_FILENO, &c, 1) == 1)
        {
            if (c == '\r' || c == '\n')
            {
                if (len > 0)
                {
                    line[len] = '\0';
                    cli_execute(line);
                    len = 0;
                }
            }
            else if (c == '\b' || c == 0x7F)
            {
                if (len > 0)
                {
                    len--;
                    printf("\b \b");
                }
            }
            else if (len < sizeof(line) - 1)
            {
                line[len++] = (char) c;
                printf("%c", c);  // echo, the viewer has no local echo
            }
        }
        else
        {
            vTaskDelay(pdMS_TO_TICKS(20));  // idle poll: the port is non-blocking
        }
    }
}

void console_cli_start(void)
{
    xTaskCreate(cli_task, "console_cli", 3072, NULL, 2, NULL);
}
