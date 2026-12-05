#include <string.h>
#include <sys/param.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_log.h>
#include "lp_uart.h"

#include <lwip/err.h>
#include <lwip/sockets.h>
#include <lwip/sys.h>
#include <lwip/netdb.h>

#include "network-serial.h"

#define SERIAL_PORT 2347
#define KEEPALIVE_IDLE 5
#define KEEPALIVE_INTERVAL 5
#define KEEPALIVE_COUNT 3
#define TAG "network-serial"

typedef struct
{
    bool connected;
    int socket_id;
} NetworkSerial;

static NetworkSerial network_serial;

bool network_serial_connected(void)
{
    return network_serial.connected;
}

/* LP UART uplink: bytes arrive while a client is connected */
static bool serial_lp_uart_connected(void* context)
{
    (void) context;
    return network_serial_connected();
}

static void serial_lp_uart_send(const uint8_t* buffer, size_t size, void* context)
{
    (void) context;
    network_serial_send((uint8_t*) buffer, size);
}

void network_serial_send(uint8_t *buffer, size_t size)
{
    if (!network_serial.connected || network_serial.socket_id < 0)
        return;

    int to_write = size;
    while (to_write > 0)
    {
        int written = send(network_serial.socket_id, buffer + (size - to_write), to_write, 0);
        if (written <= 0)
        {
            ESP_LOGE(TAG, "Error sending data: errno %d", errno);
            network_serial.connected = false;
            break;
        }
        to_write -= written;
    }
}


static void receive_and_send_to_serial(void)
{
    uint8_t buffer_rx[128];
    int rx_size = 0;

    do
    {
        rx_size = recv(network_serial.socket_id, buffer_rx, sizeof(buffer_rx), 0);
        if (rx_size > 0)
        {
            lp_uart_write((const char *)buffer_rx, rx_size);
        }
    } while (rx_size > 0);
}

static void network_serial_task(void *pvParameters)
{
    char addr_str[128];
    int addr_family = (int)pvParameters;
    int ip_protocol = 0;
    int keepAlive = 1;
    int keepIdle = KEEPALIVE_IDLE;
    int keepInterval = KEEPALIVE_INTERVAL;
    int keepCount = KEEPALIVE_COUNT;
    network_serial.connected = false;
    network_serial.socket_id = -1;
    struct sockaddr_storage dest_addr;

    if (addr_family == AF_INET)
    {
        struct sockaddr_in *dest_addr_ip4 = (struct sockaddr_in *)&dest_addr;
        dest_addr_ip4->sin_addr.s_addr = htonl(INADDR_ANY);
        dest_addr_ip4->sin_family = AF_INET;
        dest_addr_ip4->sin_port = htons(SERIAL_PORT);
        ip_protocol = IPPROTO_IP;
    }

    int listen_sock = socket(addr_family, SOCK_STREAM, ip_protocol);
    if (listen_sock < 0)
    {
        ESP_LOGE(TAG, "Unable to create socket: errno %d", errno);
        vTaskDelete(NULL);
        return;
    }
    int opt = 1;
    setsockopt(listen_sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    ESP_LOGI(TAG, "Socket created");

    int err = bind(listen_sock, (struct sockaddr *)&dest_addr, sizeof(dest_addr));
    if (err != 0)
    {
        ESP_LOGE(TAG, "Socket unable to bind: errno %d", errno);
        ESP_LOGE(TAG, "IPPROTO: %d", addr_family);
        goto CLEAN_UP;
    }
    ESP_LOGI(TAG, "Socket bound, port %d", SERIAL_PORT);

    err = listen(listen_sock, 1);
    if (err != 0)
    {
        ESP_LOGE(TAG, "Error occurred during listen: errno %d", errno);
        goto CLEAN_UP;
    }

    while (1)
    {
        ESP_LOGI(TAG, "Socket listening");

        struct sockaddr_storage source_addr;
        socklen_t addr_len = sizeof(source_addr);
        int sock = accept(listen_sock, (struct sockaddr *)&source_addr, &addr_len);
        if (sock < 0)
        {
            ESP_LOGE(TAG, "Unable to accept connection: errno %d", errno);
            break;
        }

        // Set tcp keepalive option
        setsockopt(sock, SOL_SOCKET, SO_KEEPALIVE, &keepAlive, sizeof(int));
        setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &keepIdle, sizeof(int));
        setsockopt(sock, IPPROTO_TCP, TCP_KEEPIDLE, &keepIdle, sizeof(int));
        setsockopt(sock, IPPROTO_TCP, TCP_KEEPINTVL, &keepInterval, sizeof(int));
        setsockopt(sock, IPPROTO_TCP, TCP_KEEPCNT, &keepCount, sizeof(int));

        // Convert ip address to string
        if (source_addr.ss_family == PF_INET)
        {
            inet_ntoa_r(((struct sockaddr_in *)&source_addr)->sin_addr, addr_str, sizeof(addr_str) - 1);
        }

        ESP_LOGI(TAG, "Socket accepted ip address: %s", addr_str);

        network_serial.connected = true;
        network_serial.socket_id = sock;

        receive_and_send_to_serial();

        ESP_LOGI(TAG, "Socket closed");
        network_serial.connected = false;
        network_serial.socket_id = -1;
        shutdown(sock, 0);
        close(sock);
    }

CLEAN_UP:
    close(listen_sock);
    vTaskDelete(NULL);
}

void network_serial_init(void)
{
    static LpUartSubCallbacks lp_uart_cb = {
        .connected_callback = serial_lp_uart_connected,
        .send_callback      = serial_lp_uart_send,
    };
    lp_uart_subscribe(&lp_uart_cb);

    xTaskCreate(network_serial_task, "network_serial_task", 4096, (void *)AF_INET, 5, NULL);
}
