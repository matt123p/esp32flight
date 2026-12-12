/* Script ESP-IDF transport outcomes while running the real keep-alive code. */
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include "esp_http_client.h"

struct esp_http_client { esp_http_client_config_t cfg; };
static struct esp_http_client client;
static int64_t clock_us;
static int fail_ms, attempts, created, status = 200;

int64_t esp_timer_get_time(void) { return clock_us; }
esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *cfg)
{
    created++;
    client.cfg = *cfg;
    return &client;
}
esp_err_t esp_http_client_set_url(esp_http_client_handle_t c, const char *url)
{
    c->cfg.url = url;
    return ESP_OK;
}
esp_err_t esp_http_client_set_timeout_ms(esp_http_client_handle_t c, int ms)
{
    c->cfg.timeout_ms = ms;
    return ESP_OK;
}
esp_err_t esp_http_client_perform(esp_http_client_handle_t c)
{
    ++attempts;
    esp_http_client_event_t data = {
        .event_id = HTTP_EVENT_ON_DATA, .user_data = c->cfg.user_data,
        .data = fail_ms ? "old" : "new", .data_len = 3,
    };
    c->cfg.event_handler(&data);
    if (!fail_ms) return ESP_OK;
    clock_us += 1000LL * fail_ms;
    fail_ms = 0;
    return ESP_ERR_TIMEOUT;
}
int esp_http_client_get_status_code(esp_http_client_handle_t c) { return status; }
esp_err_t esp_http_client_cleanup(esp_http_client_handle_t c) { return ESP_OK; }

/* Remaining API surface used by other functions in the translation unit. */
#define HTTP_METHOD_POST 1
#define esp_http_client_set_header(...) ((void)0)
#define esp_http_client_delete_header(...) ((void)0)
#define esp_http_client_set_post_field(...) ((void)0)
#define esp_http_client_open(...) ESP_FAIL
#define esp_http_client_fetch_headers(...) (-1)
#define esp_http_client_read(...) (-1)
#define esp_http_client_is_complete_data_received(...) false
#define esp_http_client_close(...) ESP_OK
#include "../main/http_util.c"

int main(void)
{
    const char *url = "https://fixture.invalid/";
    char buf[10];
    assert(http_get_keepalive(1, url, buf, sizeof(buf), NULL) == ESP_OK);
    assert(created == 1 && client.cfg.timeout_ms == 12000);
    assert(http_get_keepalive_t(1, url, buf, sizeof(buf), NULL, 4000) == ESP_OK);
    assert(created == 1 && client.cfg.timeout_ms == 4000);
    assert(http_get_keepalive(1, url, buf, sizeof(buf), NULL) == ESP_OK);
    assert(created == 1 && client.cfg.timeout_ms == 12000);
    attempts = 0;
    fail_ms = 1250;
    assert(http_get_keepalive_t(1, url, buf, sizeof(buf), NULL, 4000) == ESP_OK);
    assert(attempts == 2 && created == 2 && client.cfg.timeout_ms == 2750);
    assert(!strcmp(buf, "new"));
    attempts = 0;
    fail_ms = 3950;
    assert(http_get_keepalive_t(1, url, buf, sizeof(buf), NULL, 4000) == ESP_ERR_TIMEOUT);
    assert(attempts == 1);
    attempts = 0;
    status = 429;
    assert(http_get_keepalive(1, url, buf, sizeof(buf), NULL) == ESP_ERR_HTTP_BASE + 429);
    assert(attempts == 1);
    puts("keep-alive role changes and retry budgets: all ok");
}
