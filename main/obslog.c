#include "obslog.h"

#include <stdio.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "esp_log.h"
#include "alertlog.h"
#include <string.h>
#if CONFIG_CANFLIGHT_BOARD_WAVESHARE_P4_86
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/idf_additions.h"
#include "esp_heap_caps.h"
#include "freertos/task.h"
#endif

static const char *TAG = "obslog";

#define OBSLOG_MAX_BYTES (256 * 1024)

static FILE *open_log(void)
{
    struct stat st;
    if (stat(OBSLOG_PATH, &st) == 0 && st.st_size > OBSLOG_MAX_BYTES) {
        unlink(OBSLOG_OLD_PATH);
        rename(OBSLOG_PATH, OBSLOG_OLD_PATH);
        ESP_LOGI(TAG, "rotated log");
    }

    return fopen(OBSLOG_PATH, "a");
}

typedef char observation_t[128];

#if CONFIG_CANFLIGHT_BOARD_WAVESHARE_P4_86
typedef struct {
    bool alert;
    union {
        observation_t line;
        struct {
            time_t when;
            char title[64], message[128];
        } push;
    };
} log_event_t;
static QueueHandle_t s_log_queue;

static void obs_worker(void *arg)
{
    log_event_t event;
    for (;;) {
        if (!xQueueReceive(s_log_queue, &event, portMAX_DELAY)) continue;
        /* A cold poll can discover 80 aircraft at once. Rotate, open and
         * close once for that burst, preserving each observation time. */
        FILE *f = NULL;
        do {
            if (event.alert) {
                alertlog_append_at(event.push.when, event.push.title, event.push.message);
            } else {
                if (!f) f = open_log();
                if (f) fputs(event.line, f);
                else ESP_LOGW(TAG, "cannot append to observation log");
            }
        } while (xQueueReceive(s_log_queue, &event, pdMS_TO_TICKS(10)));
        if (f) fclose(f);
    }
}

void obslog_alert(const char *title, const char *message)
{
    if (!s_log_queue) {
        alertlog_append(title, message);
        return;
    }
    log_event_t event = { .alert = true };
    event.push.when = time(NULL);
    strlcpy(event.push.title, title, sizeof(event.push.title));
    strlcpy(event.push.message, message, sizeof(event.push.message));
    xQueueSend(s_log_queue, &event, portMAX_DELAY);
}

void obslog_start(void)
{
    s_log_queue = xQueueCreateWithCaps(2 * MAX_AIRCRAFT + 16, sizeof(log_event_t),
                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_log_queue && xTaskCreatePinnedToCore(obs_worker, "obslog", 4096, NULL,
                                                 2, NULL, 0) == pdPASS) return;
    if (s_log_queue) vQueueDeleteWithCaps(s_log_queue);
    s_log_queue = NULL;
    ESP_LOGW(TAG, "using synchronous observation log");
}
#endif

void obslog_append(const aircraft_t *ac, const char *airline)
{
    observation_t line;
    snprintf(line, sizeof(line), "%lld\t%s\t%s\t%s\t%s\n",
            (long long)time(NULL),
            ac->hex,
            ac->callsign[0] ? ac->callsign : "-",
            ac->type_icao[0] ? ac->type_icao : "-",
            airline != NULL && airline[0] ? airline : "-");
#if CONFIG_CANFLIGHT_BOARD_WAVESHARE_P4_86
    if (s_log_queue) {
        log_event_t event = {0};
        strlcpy(event.line, line, sizeof(event.line));
        xQueueSend(s_log_queue, &event, portMAX_DELAY);
        return;
    }
#endif
    FILE *f = open_log();
    if (f) {
        fputs(line, f);
        fclose(f);
    }
}
