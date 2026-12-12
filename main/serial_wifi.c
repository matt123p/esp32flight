#include "serial_wifi.h"

#include <stdio.h>
#include <string.h>
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "settings.h"

#define CONSOLE_UART CONFIG_ESP_CONSOLE_UART_NUM
#define WIFI_PREFIX "ESP32FLIGHT WIFI "
#define MAX_LINE_SIZE 224

static const char *TAG = "serial_wifi";

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static bool decode_hex(const char *hex, char *value, size_t capacity)
{
    size_t length = strlen(hex);
    if (length % 2 || length / 2 >= capacity) return false;

    for (size_t i = 0; i < length / 2; i++) {
        int high = hex_digit(hex[i * 2]);
        int low = hex_digit(hex[i * 2 + 1]);
        if (high < 0 || low < 0 || (high == 0 && low == 0)) return false;
        value[i] = (char)(high * 16 + low);
    }
    value[length / 2] = '\0';
    return true;
}

static bool valid_password(const char *password)
{
    size_t length = strlen(password);
    if (length == 64) {
        return strspn(password, "0123456789abcdefABCDEF") == length;
    }
    return length == 0 || (length >= 8 && length <= 63);
}

static void reply(const char *line)
{
    /* Keep replies together with the shared UART console stream. */
    puts(line);
    fflush(stdout);
}

static void process_line(char *line)
{
    if (strcmp(line, "ESP32FLIGHT PING") == 0) {
        reply("ESP32FLIGHT READY");
        return;
    }
    if (strncmp(line, WIFI_PREFIX, sizeof(WIFI_PREFIX) - 1) != 0) return;

    char *ssid_hex = line + sizeof(WIFI_PREFIX) - 1;
    char *separator = strchr(ssid_hex, ' ');
    char ssid[sizeof(settings_get()->wifi_ssid)];
    char password[sizeof(settings_get()->wifi_pass)];
    if (!separator) {
        reply("ESP32FLIGHT ERROR invalid credentials");
        return;
    }
    *separator++ = '\0';
    if (!decode_hex(ssid_hex, ssid, sizeof(ssid)) || !ssid[0] ||
        !decode_hex(separator, password, sizeof(password)) || !valid_password(password)) {
        reply("ESP32FLIGHT ERROR invalid credentials");
        return;
    }

    esp_err_t err = settings_save_wifi(ssid, password);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "settings write failed: %s", esp_err_to_name(err));
        reply("ESP32FLIGHT ERROR could not save credentials");
        return;
    }

    reply("ESP32FLIGHT SAVED");
    uart_wait_tx_done(CONSOLE_UART, pdMS_TO_TICKS(100));
    esp_restart();
}

static void serial_task(void *arg)
{
    char line[MAX_LINE_SIZE];
    size_t length = 0;
    bool overflow = false;
    uint8_t data[64];
    for (;;) {
        int received = uart_read_bytes(CONSOLE_UART, data, sizeof(data), pdMS_TO_TICKS(50));
        for (int i = 0; i < received; i++) {
            if (data[i] == '\n') {
                if (!overflow) {
                    if (length && line[length - 1] == '\r') length--;
                    line[length] = '\0';
                    process_line(line);
                }
                length = 0;
                overflow = false;
            } else if (length == sizeof(line) - 1 || data[i] == '\0') {
                overflow = true;
            } else if (!overflow) {
                line[length++] = data[i];
            }
        }
    }
}

void serial_wifi_start(void)
{
    esp_err_t err = uart_driver_install(CONSOLE_UART, 512, 0, 0, NULL, 0);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "UART unavailable: %s", esp_err_to_name(err));
        return;
    }
    if (xTaskCreate(serial_task, "serial_wifi", 4096, NULL, 3, NULL) != pdPASS) {
        uart_driver_delete(CONSOLE_UART);
        ESP_LOGW(TAG, "could not start provisioning task");
    }
}
