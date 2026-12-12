#include "notify.h"

#include "alertlog.h"

#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "http_util.h"
#include "settings.h"
#include "sdkconfig.h"
#if CONFIG_CANFLIGHT_BOARD_WAVESHARE_P4_86
#include "p4_86_audio.h"
#include "obslog.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/idf_additions.h"
#include "esp_heap_caps.h"
#include "freertos/task.h"
#endif

static const char *TAG = "notify";

static void deliver(const char *title, const char *message)
{
    const settings_t *cfg = settings_get();

    if (cfg->ntfy_topic[0] != '\0') {
        char url[96];
        snprintf(url, sizeof(url), "https://ntfy.sh/%s", cfg->ntfy_topic);
        if (http_post_text(url, message, "Title", title) == ESP_OK) {
            ESP_LOGI(TAG, "ntfy sent: %s", title);
        } else {
            ESP_LOGW(TAG, "ntfy failed: %s", title);
        }
    }

    if (cfg->webhook_url[0] != '\0') {
        char body[256];
        snprintf(body, sizeof(body),
                 "{\"source\":\"esp32flight\",\"title\":\"%s\",\"message\":\"%s\"}",
                 title, message);
        if (http_post_text(cfg->webhook_url, body,
                           "Content-Type", "application/json") != ESP_OK) {
            ESP_LOGW(TAG, "webhook failed");
        }
    }
}

#if CONFIG_CANFLIGHT_BOARD_WAVESHARE_P4_86
typedef struct {
    char title[80], message[192];
} push_t;
static QueueHandle_t s_pushes;

static void push_worker(void *arg)
{
    push_t push;
    for (;;) {
        if (xQueueReceive(s_pushes, &push, portMAX_DELAY)) {
            deliver(push.title, push.message);
        }
    }
}

void notify_start(void)
{
    const settings_t *cfg = settings_get();
    if (!cfg->ntfy_topic[0] && !cfg->webhook_url[0]) return;
    s_pushes = xQueueCreateWithCaps(96, sizeof(push_t),
                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_pushes && xTaskCreatePinnedToCore(push_worker, "push", 6144, NULL, 2,
                                           NULL, 0) == pdPASS) return;
    if (s_pushes) vQueueDeleteWithCaps(s_pushes);
    s_pushes = NULL;
    ESP_LOGW(TAG, "using synchronous alert delivery");
}
#endif

void notify_send(const char *title, const char *message)
{
    /* Keep timestamps and the local chime independent of remote delivery. */
#if CONFIG_CANFLIGHT_BOARD_WAVESHARE_P4_86
    obslog_alert(title, message);
    p4_86_audio_notify();
    if (s_pushes) {
        push_t push;
        strlcpy(push.title, title, sizeof(push.title));
        strlcpy(push.message, message, sizeof(push.message));
        if (xQueueSend(s_pushes, &push, 0)) return;
        ESP_LOGW(TAG, "push queue full, delivering synchronously");
    }
#else
    alertlog_append(title, message);
#endif
    deliver(title, message);
}
