#include "audio_scan.h"
#include "persistent_dict.h"

#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include <stdbool.h>
#include <string.h>

static const char *TAG = "audio_scan";

#define SCAN_BAUD 9600
#define PULL_SETTLE_MS 2       /* ~45k pull into wiring capacitance settles in microseconds */
#define REPLY_WAIT_MS 120      /* modules answer a status query within ~50 ms */
#define UART_BUF_SIZE 256

static volatile bool scan_running = false;

/* Pins never touched on the ESP32-S3: strapping pins, USB D-/D+, flash and
 * octal PSRAM (26-37), and the console UART. */
static bool is_reserved_pin(int pin)
{
#if CONFIG_IDF_TARGET_ESP32S3
    if (pin == 0 || pin == 3 || pin == 45 || pin == 46) return true; /* strapping */
    if (pin == 19 || pin == 20) return true;                         /* USB */
    if (pin >= 26 && pin <= 37) return true;                         /* flash / PSRAM */
    if (pin == 43 || pin == 44) return true;                         /* console UART0 */
    return false;
#else
    (void)pin;
    return true; /* Pin map only checked for the ESP32-S3 */
#endif
}

static void mark_pin(bool *used, const cJSON *value)
{
    if (cJSON_IsNumber(value) && value->valueint >= 0 && value->valueint < GPIO_NUM_MAX) {
        used[value->valueint] = true;
    }
}

/* Every pin named anywhere in the system settings counts as in use. */
static void mark_configured_pins(bool *used)
{
    persistent_dict_t *sys = persistent_dict_open(STORAGE_SYSTEM_SETTINGS_FILE);
    if (!sys) return;

    cJSON *pins = persistent_dict_get_dup(sys, "pins");
    cJSON *item;
    cJSON_ArrayForEach(item, pins) mark_pin(used, item);
    cJSON_Delete(pins);

    cJSON *strips = persistent_dict_get_dup(sys, "neopixels");
    cJSON_ArrayForEach(item, strips) mark_pin(used, cJSON_GetObjectItem(item, "pin"));
    cJSON_Delete(strips);

    cJSON *billboard = persistent_dict_get_dup(sys, "billboard");
    mark_pin(used, cJSON_GetObjectItem(billboard, "mosi"));
    mark_pin(used, cJSON_GetObjectItem(billboard, "clk"));
    mark_pin(used, cJSON_GetObjectItem(billboard, "cs"));
    cJSON_Delete(billboard);

    cJSON *players = persistent_dict_get_dup(sys, "audio_players");
    cJSON_ArrayForEach(item, players) {
        mark_pin(used, cJSON_GetObjectItem(item, "tx_pin"));
        mark_pin(used, cJSON_GetObjectItem(item, "rx_pin"));
    }
    cJSON_Delete(players);
}

/* Leave a pin floating: GPIO function, input and output disabled, no pulls. */
static void release_pin(int pin)
{
    gpio_reset_pin(pin);
    gpio_set_pull_mode(pin, GPIO_FLOATING);
    gpio_set_direction(pin, GPIO_MODE_DISABLE);
}

static int read_with_pull(int pin, gpio_pull_mode_t pull)
{
    gpio_set_pull_mode(pin, pull);
    vTaskDelay(pdMS_TO_TICKS(PULL_SETTLE_MS));
    return gpio_get_level(pin);
}

/* Status query frame (command 0x42), feedback requested. */
static void build_query_frame(uint8_t *frame)
{
    frame[0] = 0x7E;
    frame[1] = 0xFF;
    frame[2] = 0x06;
    frame[3] = 0x42;
    frame[4] = 0x01;
    frame[5] = 0x00;
    frame[6] = 0x00;
    int16_t checksum = -(int16_t)(frame[1] + frame[2] + frame[3] + frame[4] + frame[5] + frame[6]);
    frame[7] = (checksum >> 8) & 0xFF;
    frame[8] = checksum & 0xFF;
    frame[9] = 0xEF;
}

/* A module's reply to the status query. Feedback 0x00 tells it apart from
 * our own frame echoing back (feedback 0x01) if two pins are joined; the
 * checksum rules out noise. */
static bool contains_status_reply(const uint8_t *data, int len)
{
    for (int i = 0; i + 9 < len; i++) {
        const uint8_t *f = &data[i];
        if (f[0] != 0x7E || f[9] != 0xEF) continue;
        if (f[1] != 0xFF || f[2] != 0x06 || f[3] != 0x42 || f[4] != 0x00) continue;
        int16_t expected = -(int16_t)(f[1] + f[2] + f[3] + f[4] + f[5] + f[6]);
        if (f[7] == ((expected >> 8) & 0xFF) && f[8] == (expected & 0xFF)) return true;
    }
    return false;
}

/* True if `found` already has a module answering on rx_pin. */
static bool json_found_rx(const cJSON *found, int rx_pin)
{
    const cJSON *f;
    cJSON_ArrayForEach(f, found) {
        const cJSON *rx = cJSON_GetObjectItem(f, "rx_pin");
        if (cJSON_IsNumber(rx) && rx->valueint == rx_pin) return true;
    }
    return false;
}

static int free_uart_port(void)
{
    for (int port = UART_NUM_1; port < SOC_UART_NUM; port++) {
        if (!uart_is_driver_installed(port)) return port;
    }
    return -1;
}

cJSON *audio_scan_run(void)
{
    cJSON *result = cJSON_CreateObject();

    if (scan_running) {
        cJSON_AddStringToObject(result, "error", "A scan is already running.");
        return result;
    }
    scan_running = true;

#if !CONFIG_IDF_TARGET_ESP32S3
    cJSON_AddStringToObject(result, "error", "Pin scanning is only supported on the ESP32-S3.");
    scan_running = false;
    return result;
#endif

    int port = free_uart_port();
    if (port < 0) {
        cJSON_AddStringToObject(result, "error",
            "Every UART is in use by the configured audio modules, so there's none free to scan with.");
        scan_running = false;
        return result;
    }

    bool used[GPIO_NUM_MAX] = { false };
    mark_configured_pins(used);
    ESP_LOGI(TAG, "Starting scan for MP3 modules on UART%d", port);

    cJSON *found = cJSON_AddArrayToObject(result, "found");
    cJSON *high_json = cJSON_AddArrayToObject(result, "driven_high");
    cJSON *low_json = cJSON_AddArrayToObject(result, "driven_low");
    cJSON *float_json = cJSON_AddArrayToObject(result, "floating");
    cJSON *skipped_json = cJSON_AddArrayToObject(result, "skipped");

    /* 1. Classify every candidate pin by reading it only. */
    int listen_pins[GPIO_NUM_MAX], listen_count = 0;   /* driven high */
    int send_pins[GPIO_NUM_MAX], send_count = 0;       /* floating or driven high */
    for (int pin = 0; pin < GPIO_NUM_MAX; pin++) {
        if (!GPIO_IS_VALID_GPIO(pin)) continue;
        if (is_reserved_pin(pin)) {
            ESP_LOGI(TAG, "GPIO %d: skipped (reserved: flash/PSRAM, USB, console or strapping)", pin);
            continue;
        }
        if (used[pin]) {
            ESP_LOGI(TAG, "GPIO %d: skipped (used in system settings)", pin);
            cJSON_AddItemToArray(skipped_json, cJSON_CreateNumber(pin));
            continue;
        }

        gpio_reset_pin(pin);
        gpio_set_direction(pin, GPIO_MODE_INPUT);
        int with_pulldown = read_with_pull(pin, GPIO_PULLDOWN_ONLY);
        int with_pullup = read_with_pull(pin, GPIO_PULLUP_ONLY);
        release_pin(pin);

        ESP_LOGI(TAG, "GPIO %d: reads %d with pull-down, %d with pull-up -> %s", pin,
                 with_pulldown, with_pullup,
                 (with_pulldown && with_pullup) ? "driven high (possible module TX)" :
                 (!with_pulldown && !with_pullup) ? "held low" : "floating (unconnected or an input)");

        if (with_pulldown && with_pullup) {
            cJSON_AddItemToArray(high_json, cJSON_CreateNumber(pin));
            listen_pins[listen_count++] = pin;
            if (GPIO_IS_VALID_OUTPUT_GPIO(pin)) send_pins[send_count++] = pin;
        } else if (!with_pulldown && !with_pullup) {
            cJSON_AddItemToArray(low_json, cJSON_CreateNumber(pin));
        } else {
            cJSON_AddItemToArray(float_json, cJSON_CreateNumber(pin));
            if (GPIO_IS_VALID_OUTPUT_GPIO(pin)) send_pins[send_count++] = pin;
        }
    }
    ESP_LOGI(TAG, "Scan on UART%d: %d pin(s) driven high, %d to try sending on",
             port, listen_count, send_count);

    if (listen_count == 0) {
        ESP_LOGI(TAG, "No pins are driven high, so there's no module TX line to listen on; done");
        scan_running = false;
        return result; /* Nothing idles high, so no module TX line to listen on */
    }

    /* 2. For each line idling high, try every send pin until a module answers. */
    uart_config_t cfg = {
        .baud_rate = SCAN_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    if (uart_driver_install(port, UART_BUF_SIZE, 0, 0, NULL, 0) != ESP_OK ||
        uart_param_config(port, &cfg) != ESP_OK) {
        uart_driver_delete(port);
        cJSON_AddStringToObject(result, "error", "Couldn't set up a UART to scan with.");
        scan_running = false;
        return result;
    }

    uint8_t query[10];
    build_query_frame(query);
    bool send_used[GPIO_NUM_MAX] = { false };

    for (int l = 0; l < listen_count; l++) {
        int rx_pin = listen_pins[l];
        ESP_LOGI(TAG, "Listening on GPIO %d for a module's reply", rx_pin);
        for (int s = 0; s < send_count; s++) {
            int tx_pin = send_pins[s];
            if (tx_pin == rx_pin || send_used[tx_pin]) continue;

            uart_set_pin(port, tx_pin, rx_pin, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
            gpio_set_drive_capability(tx_pin, GPIO_DRIVE_CAP_0);
            vTaskDelay(pdMS_TO_TICKS(5));
            uart_flush_input(port);

            uart_write_bytes(port, (const char *)query, sizeof(query));
            uart_wait_tx_done(port, pdMS_TO_TICKS(50));

            uint8_t reply[32];
            int len = uart_read_bytes(port, reply, sizeof(reply), pdMS_TO_TICKS(REPLY_WAIT_MS));

            /* Disconnect the TX pin from the UART before the next pair. */
            release_pin(tx_pin);

            if (len > 0 && contains_status_reply(reply, len)) {
                ESP_LOGI(TAG, "  query on GPIO %d -> valid module reply on GPIO %d", tx_pin, rx_pin);
                ESP_LOGI(TAG, "Module found: ESP32 TX=%d (module RX), ESP32 RX=%d (module TX)",
                         tx_pin, rx_pin);
                cJSON *entry = cJSON_CreateObject();
                cJSON_AddNumberToObject(entry, "tx_pin", tx_pin);
                cJSON_AddNumberToObject(entry, "rx_pin", rx_pin);
                cJSON_AddItemToArray(found, entry);
                send_used[tx_pin] = true;
                break;
            }
            if (len > 0) {
                ESP_LOGI(TAG, "  query on GPIO %d -> %d byte(s) back, not a module reply", tx_pin, len);
            } else {
                ESP_LOGI(TAG, "  query on GPIO %d -> no reply", tx_pin);
            }
        }
        if (!json_found_rx(found, rx_pin)) {
            ESP_LOGI(TAG, "No module answered on GPIO %d", rx_pin);
        }
        release_pin(rx_pin);
    }

    uart_driver_delete(port);
    for (int s = 0; s < send_count; s++) release_pin(send_pins[s]);
    for (int l = 0; l < listen_count; l++) release_pin(listen_pins[l]);

    ESP_LOGI(TAG, "Scan done: %d module(s) found", cJSON_GetArraySize(found));
    scan_running = false;
    return result;
}
