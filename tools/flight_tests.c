#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "flight_data.h"
#include "http_util.h"
#include "poll_schedule.h"
#include "settings.h"
#include "types.h"

static settings_t cfg = { .show_classes = FCLS_ALL_MASK };
static int64_t now_ms = 100000;
static int calls[4], timeout[3], lag_ms[3], count[4] = {1, 2, 3, 1};
static esp_err_t result[4];
static aircraft_list_t list;

settings_t *settings_get(void) { return &cfg; }
int64_t esp_timer_get_time(void) { return now_ms * 1000; }
void http_keepalive_set_header(int slot, const char *key, const char *value)
{
    assert(slot == 2 && !strcmp(key, "X-API-Key") && *value);
}

static esp_err_t reply(int i, char *buf, size_t cap, size_t *size)
{
    calls[i]++;
    if (result[i]) return result[i];
    size_t n = snprintf(buf, cap, "{\"%s\":[", i == 3 ? "aircraft" : "ac");
    for (int j = 0; j < count[i]; j++) {
        n += snprintf(buf + n, cap - n,
                      "%s{\"hex\":\"%06x\",\"flight\":\"ABC%d\",\"lat\":51.0,"
                      "\"lon\":1.0,\"dst\":%.2f,\"t\":\"B738\"}",
                      j ? "," : "", j + 1, i, (j + 1) * 0.25);
        assert(n + 3 < cap);
    }
    strcpy(buf + n, "]}");
    if (size) *size = n + 2;
    return ESP_OK;
}

esp_err_t http_get_to_buffer(const char *url, char *buf, size_t cap, size_t *len)
{
    return reply(3, buf, cap, len);
}
esp_err_t http_get_to_buffer_t(const char *url, char *buf, size_t cap, size_t *len, int ms)
{
    return reply(0, buf, cap, len);
}
esp_err_t http_get_keepalive_t(int slot, const char *url, char *buf, size_t cap, size_t *len, int ms)
{
    timeout[slot] = ms;
    now_ms += lag_ms[slot];
    return reply(slot, buf, cap, len);
}
esp_err_t http_get_keepalive(int slot, const char *url, char *buf, size_t cap, size_t *len)
{
    return http_get_keepalive_t(slot, url, buf, cap, len, 12000);
}

static int previews;
static int64_t preview_ms;
static void preview(const aircraft_list_t *first)
{
    assert(first->count > 0 && first->count < MAX_AIRCRAFT);
    assert(!previews++);
    preview_ms = now_ms;
}

static void poll(void)
{
    memset(calls, 0, sizeof(calls));
    previews = 0;
    now_ms += 16000;
    assert(flight_fetch_nearby(51, 1, 54, &list, preview) == ESP_OK);
}

int main(void)
{
    assert(poll_wait_ms(1000, 1000, 8000) == 8000);
    assert(poll_wait_ms(1000, 2750, 8000) == 6250);
    assert(poll_wait_ms(1000, 9000, 8000) == 1);
    assert(poll_wait_ms(1000, 19100, 8000) == 5900);
    types_init();
    FILE *f = fopen("assets/types.tsv", "r");
    assert(f);
    char line[512], desc[512];
    int rows = 0;
    while (fgets(line, sizeof(line), f)) {
        char *tab = strchr(line, '\t');
        assert(tab);
        *tab++ = 0;
        tab[strcspn(tab, "\n")] = 0;
        assert(types_lookup(line, desc, sizeof(desc)) && !strcmp(tab, desc));
        rows++;
    }
    fclose(f);
    assert(rows > 0 && !types_lookup("UNKNOWN-TYPE", desc, sizeof(desc)));

    poll();
    assert(calls[0] == 1 && !calls[1] && !calls[2] && list.count == 1);
    count[0] = MAX_AIRCRAFT + 5;
    poll();
    assert(list.count == MAX_AIRCRAFT && !calls[1] && !calls[2]);
    count[0] = 1;
    poll();
    assert(list.count == 2 && !strcmp(list.ac[0].callsign, "ABC0"));
    assert(!strcmp(list.ac[1].callsign, "ABC1") && !calls[2]);
    result[0] = ESP_FAIL;
    poll();
    assert(calls[0] == 1 && calls[1] == 1 && timeout[1] == 12000);
    result[0] = ESP_OK;
    strcpy(cfg.apl_key, "fixture");
    lag_ms[1] = 3900;
    poll();
    assert(timeout[1] == 4000 && timeout[2] == 1100 && list.count == 3);
    lag_ms[1] = 5100;
    result[1] = ESP_ERR_TIMEOUT;
    poll();
    assert(!calls[2] && list.count == 1);
    assert(previews == 1 && now_ms - preview_ms == 5100);
    lag_ms[1] = 0;
    result[1] = ESP_OK;
    cfg.local_adsb_use = cfg.local_merge = true;
    strcpy(cfg.local_adsb, "http://127.0.0.1/fixture");
    count[3] = MAX_AIRCRAFT;
    poll();
    assert(!previews && calls[3] == 1 && !calls[0] && !calls[1] && !calls[2]);
    count[3] = 1;
    poll();
    assert(list.count == 3 && !strcmp(list.ac[0].callsign, "ABC3"));
    assert(previews == 1 && timeout[0] == 4000);
    printf("flight polling, merge budgets and %d type lookups: all ok\n", rows);
}
