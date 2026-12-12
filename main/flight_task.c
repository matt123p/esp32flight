#include "flight_task.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_wifi.h"
#include "esp_timer.h"
#include "lvgl.h"
#include "sdkconfig.h"

#include "flight_data.h"
#include "metadata_lock.h"
#include "runways.h"
#include "poll_schedule.h"
#if CONFIG_CANFLIGHT_BOARD_WAVESHARE_P4_86
#include "freertos/semphr.h"
#endif
#include "geolocate.h"
#include "geocode.h"
#include "airlines.h"
#include "lvgl_port.h"
#include "routes.h"
#include "settings.h"
#include "clock_fmt.h"
#include <math.h>
#include "geo_math.h"
#include "http_util.h"
#include "faflight.h"
#include "lang.h"
#include "mqtt_pub.h"
#include "notify.h"
#include "obslog.h"
#include "airports.h"
#include "dailystats.h"
#include "metar.h"
#include "extras.h"
#include "sky.h"
#include "ships.h"
#include "airspace.h"
#include "regcountry.h"
#include "trails.h"
#include "tz.h"
#include "waveshare_rgb_lcd_port.h"
#include "ui.h"
#include "weather.h"
#include "web_server.h"
#include "wifi_mgr.h"
#include "esp_app_desc.h"

static const char *TAG = "flight_task";

/* New adsbdb lookups per poll cycle - keep the free service happy. */
#define MAX_ROUTE_LOOKUPS_PER_CYCLE 8
/* Only resolve routes for the closest N aircraft. */
#define ROUTE_LOOKUP_TOP_N MAX_AIRCRAFT

static void set_status(const char *text)
{
    if (lvgl_port_lock(1000)) {
        ui_set_status(text);
        lvgl_port_unlock();
    }
}

/* Session stats (also exposed on the web panel and the stats view) */
static struct {
    uint32_t *seen;          /* open-addressed hex set in PSRAM, 0 = empty slot */
    int      seen_cap;       /* power of two */
    int      unique;
    int      max_alt_ft;
    float    max_gs_kt;
    float    max_dist_km;
    char     max_dist_cs[CALLSIGN_LEN];
    uint16_t hours[24];
    struct {
        char     code[4];
        uint16_t n;
    } airlines[32];
    int      airlines_n;
} s_stats;

void flight_stats_get(app_stats_t *out)
{
    memset(out, 0, sizeof(*out));
    out->unique = s_stats.unique;
    out->max_alt_ft = s_stats.max_alt_ft;
    out->max_gs_kt = s_stats.max_gs_kt;
    out->max_dist_km = s_stats.max_dist_km;
    strlcpy(out->max_dist_cs, s_stats.max_dist_cs, sizeof(out->max_dist_cs));
    memcpy(out->hours, s_stats.hours, sizeof(out->hours));

    /* top 8 airlines by count */
    bool used[32] = { 0 };
    for (int k = 0; k < 8; k++) {
        int best = -1;
        for (int i = 0; i < s_stats.airlines_n; i++) {
            if (!used[i] && (best < 0 || s_stats.airlines[i].n > s_stats.airlines[best].n)) {
                best = i;
            }
        }
        if (best < 0) {
            break;
        }
        used[best] = true;
        strlcpy(out->top[k].code, s_stats.airlines[best].code, sizeof(out->top[k].code));
        out->top[k].n = s_stats.airlines[best].n;
        out->top_n = k + 1;
    }
}

static void count_airline(const aircraft_t *ac)
{
    if (!flight_is_airline(ac)) {
        return;
    }
    char code[4] = { ac->callsign[0], ac->callsign[1], ac->callsign[2], '\0' };
    for (int i = 0; i < s_stats.airlines_n; i++) {
        if (strcmp(s_stats.airlines[i].code, code) == 0) {
            s_stats.airlines[i].n++;
            return;
        }
    }
    if (s_stats.airlines_n < 32) {
        strlcpy(s_stats.airlines[s_stats.airlines_n].code, code, 4);
        s_stats.airlines[s_stats.airlines_n].n = 1;
        s_stats.airlines_n++;
    }
}

/* Session set of seen aircraft. It used to be a fixed 1024-entry array:
 * past that every later aircraft counted as already seen, so the unique
 * counter froze (#39) and hourly stats, top airlines, the log and
 * watchlist pushes silently stopped for the rest of the session. Now a
 * hash set that doubles at 75 % load. Returns true for a first sighting. */
static bool seen_insert(uint32_t key)
{
    if (s_stats.unique * 4 >= s_stats.seen_cap * 3) {
        int ncap = s_stats.seen_cap ? s_stats.seen_cap * 2 : 2048;
        uint32_t *t = heap_caps_calloc(ncap, sizeof(uint32_t), MALLOC_CAP_SPIRAM);
        if (t != NULL) {
            for (int i = 0; i < s_stats.seen_cap; i++) {
                uint32_t k = s_stats.seen[i];
                if (k != 0) {
                    uint32_t j = (k * 2654435761u) & (uint32_t)(ncap - 1);
                    while (t[j] != 0) {
                        j = (j + 1) & (uint32_t)(ncap - 1);
                    }
                    t[j] = k;
                }
            }
            free(s_stats.seen);
            s_stats.seen = t;
            s_stats.seen_cap = ncap;
        } else if (s_stats.seen_cap == 0 || s_stats.unique >= s_stats.seen_cap - 1) {
            return false;   /* no memory and no room: stop counting, never spin */
        }
    }
    uint32_t mask = (uint32_t)(s_stats.seen_cap - 1);
    uint32_t j = (key * 2654435761u) & mask;
    while (s_stats.seen[j] != 0) {
        if (s_stats.seen[j] == key) {
            return false;
        }
        j = (j + 1) & mask;
    }
    s_stats.seen[j] = key;
    s_stats.unique++;
    return true;
}

static void stats_update(const aircraft_list_t *list)
{
    for (int i = 0; i < list->count; i++) {
        const aircraft_t *ac = &list->ac[i];
        bool tisb = ac->hex[0] == '~';
        uint32_t h = (uint32_t)strtoul(tisb ? ac->hex + 1 : ac->hex, NULL, 16) & 0xFFFFFFu;
        /* top bit keeps 0 free as "empty"; non-ICAO (~) addresses apart */
        uint32_t key = h | 0x80000000u | (tisb ? 0x01000000u : 0);
        if (seen_insert(key)) {

            /* first sighting this session */
            time_t now = time(NULL);
            if (now > 1600000000) {
                time_t local = now + (tz_home_known() ? tz_home_offset() : 0);
                struct tm tm;
                gmtime_r(&local, &tm);
                s_stats.hours[tm.tm_hour]++;
            }
            count_airline(ac);
            obslog_append(ac, NULL);

            if (flight_is_interesting(ac, settings_get()->watch_regs)) {
                char msg[128];
                snprintf(msg, sizeof(msg), "%s (%s) %s, %d ft, %.1f km away",
                         ac->callsign[0] ? ac->callsign : ac->hex,
                         ac->type_icao[0] ? ac->type_icao : "?",
                         ac->military ? "military" : "watchlist",
                         ac->alt_baro_ft, ac->dist_nm * 1.852);
                notify_send("esp32flight: interesting aircraft", msg);
            }
        }
        if (ac->alt_baro_ft > s_stats.max_alt_ft) {
            s_stats.max_alt_ft = ac->alt_baro_ft;
        }
        /* Fastest record (#47): MLAT/TIS-B positions jump now and then and
         * the aggregators derive ground speed from them, giving 1000+ kt
         * airliners. A subsonic airliner tops out near 700 kt even in the
         * jet stream; only military traffic may go beyond 760 kt. */
        float gs_cap = ac->military ? 1500.0f : 760.0f;
        if (ac->gs_kts <= gs_cap && ac->gs_kts > s_stats.max_gs_kt) {
            s_stats.max_gs_kt = ac->gs_kts;
        }
        float dkm = ac->dist_nm >= 0 ? ac->dist_nm * 1.852f : 0;
        if (dkm > s_stats.max_dist_km) {
            s_stats.max_dist_km = dkm;
            strlcpy(s_stats.max_dist_cs, ac->callsign[0] ? ac->callsign : ac->hex,
                    sizeof(s_stats.max_dist_cs));
        }
    }
}

/* Push-notify each emergency squawk only once per session */
static void maybe_notify_emergency(const aircraft_t *ac)
{
    static char notified[8][CALLSIGN_LEN];
    static int notified_next;
    const char *id = ac->callsign[0] ? ac->callsign : ac->hex;
    for (int i = 0; i < 8; i++) {
        if (strcmp(notified[i], id) == 0) {
            return;
        }
    }
    strlcpy(notified[notified_next], id, CALLSIGN_LEN);
    notified_next = (notified_next + 1) % 8;

    char msg[96];
    snprintf(msg, sizeof(msg), "%s squawking %s, %d ft, %.1f km away",
             id, ac->squawk, ac->alt_baro_ft, ac->dist_nm * 1.852);
    notify_send("esp32flight: EMERGENCY", msg);
}

/* Flyover prediction: push once per hex when an interesting aircraft will
 * pass within 5 km in the next 15 minutes. */
static void maybe_notify_cpa(const aircraft_list_t *list, double home_lat, double home_lon)
{
    if (!settings_get()->cpa_alerts) {
        return;
    }
    static char notified[12][ICAO_HEX_LEN];
    static int notified_next;

    for (int i = 0; i < list->count; i++) {
        const aircraft_t *ac = &list->ac[i];
        if (!ac->has_pos || ac->on_ground) {
            continue;
        }
        if (!settings_get()->cpa_all &&
            !flight_is_interesting(ac, settings_get()->watch_regs)) {
            continue;
        }
        double t_s, cpa_km;
        if (!geo_cpa(home_lat, home_lon, ac->lat, ac->lon,
                     ac->track_deg, ac->gs_kts, &t_s, &cpa_km)) {
            continue;
        }
        if (cpa_km > 5.0 || t_s > 15 * 60) {
            continue;
        }
        bool known = false;
        for (int k = 0; k < 12; k++) {
            if (strcmp(notified[k], ac->hex) == 0) {
                known = true;
                break;
            }
        }
        if (known) {
            continue;
        }
        strlcpy(notified[notified_next], ac->hex, ICAO_HEX_LEN);
        notified_next = (notified_next + 1) % 12;

        char msg[128];
        snprintf(msg, sizeof(msg), "%s (%s) passes in ~%d min at %.1f km, %d ft",
                 ac->callsign[0] ? ac->callsign : ac->hex,
                 ac->type_icao[0] ? ac->type_icao : "?",
                 (int)(t_s / 60), cpa_km, ac->alt_baro_ft);
        notify_send("esp32flight: flyover incoming", msg);
        ui_flyover_banner(ac->callsign[0] ? ac->callsign : ac->hex,
                          (int)(t_s / 60), cpa_km);
    }
}

/* Once a day: compare the newest GitHub release against the running build */
static void check_updates(void)
{
    char *buf = heap_caps_malloc(16 * 1024, MALLOC_CAP_SPIRAM);
    if (buf == NULL) {
        return;
    }
    if (http_get_to_buffer_hdr(
            "https://api.github.com/repos/theqkash/esp32flight/releases/latest",
            buf, 16 * 1024, NULL,
            "Accept", "application/vnd.github+json") == ESP_OK) {
        cJSON *root = cJSON_Parse(buf);
        const cJSON *tag = root ? cJSON_GetObjectItem(root, "tag_name") : NULL;
        if (cJSON_IsString(tag)) {
            int lmaj = 0, lmin = 0, lpat = 0, cmaj = 0, cmin = 0, cpat = 0;
            sscanf(tag->valuestring, "v%d.%d.%d", &lmaj, &lmin, &lpat);
            sscanf(esp_app_get_description()->version, "%d.%d.%d", &cmaj, &cmin, &cpat);
            long latest = (long)lmaj * 1000000 + lmin * 1000 + lpat;
            long current = (long)cmaj * 1000000 + cmin * 1000 + cpat;
            if (latest > current) {
                ESP_LOGI(TAG, "update available: %s (running %s)",
                         tag->valuestring, esp_app_get_description()->version);
                if (lvgl_port_lock(1000)) {
                    ui_set_update_available(true, tag->valuestring);
                    lvgl_port_unlock();
                }
            }
        }
        if (root != NULL) {
            cJSON_Delete(root);
        }
    }
    free(buf);
}

/* NULL if no emergency squawk on the list */
static const aircraft_t *find_emergency(const aircraft_list_t *list)
{
    static const char *codes[] = { "7700", "7500", "7600" };
    for (size_t c = 0; c < 3; c++) {
        for (int i = 0; i < list->count; i++) {
            if (strcmp(list->ac[i].squawk, codes[c]) == 0) {
                return &list->ac[i];
            }
        }
    }
    return NULL;
}

static void publish_web_state(const aircraft_list_t *list, const weather_t *wx,
                              double lat, double lon, const char *city, int radius_nm)
{
    /* scalars for /metrics first: Prometheus scrapes must stay fresh even
     * when no browser keeps the full JSON build alive */
    web_metrics_publish(list->count, s_stats.unique, s_stats.max_alt_ft,
                        list->count > 0 && list->ac[0].dist_nm >= 0
                            ? list->ac[0].dist_nm * 1.852 : 0.0);
    if (!web_state_wanted()) {
        return;   /* nobody is looking at /api/state right now */
    }
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "city", city);
    cJSON_AddNumberToObject(root, "lat", lat);
    cJSON_AddNumberToObject(root, "lon", lon);
    cJSON_AddNumberToObject(root, "radius_km", (int)(radius_nm * 1.852));
    if (wx->valid) {
        cJSON *jw = cJSON_AddObjectToObject(root, "weather");
        cJSON_AddNumberToObject(jw, "temp_c", (int)(wx->temp_c + 0.5f));
        cJSON_AddStringToObject(jw, "desc", weather_code_str(wx->code));
        cJSON_AddNumberToObject(jw, "wind_kmh", (int)wx->wind_kmh);
    }
    /* Network info for the panel */
    cJSON *jn = cJSON_AddObjectToObject(root, "net");
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip_info;
    if (netif != NULL && esp_netif_get_ip_info(netif, &ip_info) == ESP_OK) {
        char ip[16];
        snprintf(ip, sizeof(ip), IPSTR, IP2STR(&ip_info.ip));
        cJSON_AddStringToObject(jn, "ip", ip);
#ifndef APKFLIGHT   /* a desktop-class heap number is just noise */
        cJSON_AddNumberToObject(jn, "heap_int",
                                (double)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
#endif
        snprintf(ip, sizeof(ip), IPSTR, IP2STR(&ip_info.gw));
        cJSON_AddStringToObject(jn, "gateway", ip);
    }
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        cJSON_AddStringToObject(jn, "ssid", (const char *)ap.ssid);
        cJSON_AddNumberToObject(jn, "rssi", ap.rssi);
        cJSON_AddNumberToObject(jn, "channel", ap.primary);
    }
#ifdef APKFLIGHT
    /* no mDNS in the app - the panel is reached by ip:8080 */
#else
    cJSON_AddStringToObject(jn, "mdns", "esp32flight.local");
#endif
    /* ota_enabled is injected live by the /api/state handler, not cached here */

    cJSON_AddBoolToObject(root, "metric", settings_get()->metric_units);
    iss_state_t iss;
    if (extras_get_iss(&iss)) {
        cJSON *ji = cJSON_AddObjectToObject(root, "iss");
        cJSON_AddNumberToObject(ji, "lat", iss.lat);
        cJSON_AddNumberToObject(ji, "lon", iss.lon);
        cJSON_AddNumberToObject(ji, "alt_km", (int)iss.alt_km);
        cJSON_AddNumberToObject(ji, "dist_km", (int)iss.dist_km);
        cJSON_AddNumberToObject(ji, "elev_deg", (int)iss.elev_deg);
        cJSON_AddNumberToObject(ji, "az_deg", (int)iss.az_deg);
    }
    sky_state_t sky;
    if (sky_get(&sky)) {
        cJSON *jk = cJSON_AddObjectToObject(root, "sky");
        char line[200];
        size_t ln = 0;
        line[0] = '\0';
        if (sky.wind_valid) {
            cJSON_AddNumberToObject(jk, "wind250_kt", sky.wind_kt);
            cJSON_AddNumberToObject(jk, "wind250_dir", sky.wind_dir);
            ln += snprintf(line + ln, sizeof(line) - ln, "Wind at FL340: %d kt from %d\xC2\xB0",
                           sky.wind_kt, sky.wind_dir);
        }
        if (sky.kp_valid && ln < sizeof(line)) {
            cJSON_AddNumberToObject(jk, "kp", (int)(sky.kp * 100) / 100.0);
            cJSON_AddNumberToObject(jk, "kp_needed", (int)(sky.kp_needed * 10) / 10.0);
            if (sky.kp_needed <= 9.0f) {
                ln += snprintf(line + ln, sizeof(line) - ln, "%sKp %.1f (aurora here from ~%.0f)",
                               ln ? " \xC2\xB7 " : "", (double)sky.kp, (double)sky.kp_needed);
            } else {
                ln += snprintf(line + ln, sizeof(line) - ln, "%sKp %.1f (too far from the poles for aurora)",
                               ln ? " \xC2\xB7 " : "", (double)sky.kp);
            }
        }
        if (sky.sats_on) {
            cJSON_AddNumberToObject(jk, "sats_visible", sky.n_vis);
            cJSON *jv = cJSON_AddArrayToObject(jk, "sats");
            for (int i = 0; i < SKY_MAX_VIS && sky.vis[i].name[0]; i++) {
                cJSON *e = cJSON_CreateObject();
                cJSON_AddStringToObject(e, "name", sky.vis[i].name);
                cJSON_AddNumberToObject(e, "el", (int)sky.vis[i].el);
                cJSON_AddNumberToObject(e, "az", (int)sky.vis[i].az);
                cJSON_AddItemToArray(jv, e);
            }
            if (sky.n_vis > 0 && ln < sizeof(line)) {
                ln += snprintf(line + ln, sizeof(line) - ln, "%s%d satellites visible, highest %s %d\xC2\xB0",
                               ln ? " \xC2\xB7 " : "", sky.n_vis, sky.vis[0].name, (int)sky.vis[0].el);
            }
            if (sky.pass_valid) {
                cJSON *jp = cJSON_AddObjectToObject(jk, "next_pass");
                cJSON_AddStringToObject(jp, "name", sky.pass_name);
                cJSON_AddNumberToObject(jp, "start", (double)sky.pass_start);
                cJSON_AddNumberToObject(jp, "max_el", (int)sky.pass_max_el);
                cJSON_AddNumberToObject(jp, "az_rise", (int)sky.pass_az_rise);
                cJSON_AddNumberToObject(jp, "az_max", (int)sky.pass_az_max);
            }
        }
        cJSON_AddStringToObject(jk, "line", line);
    }
    if (settings_get()->airspace_enabled && settings_get()->airspace_web &&
        airspace_version() > 0) {
        cJSON_AddNumberToObject(root, "asp_ver", airspace_version());
    }
    sonde_t sondes[MAX_SONDES];
    int n_sondes = extras_get_sondes(sondes, MAX_SONDES);
    if (n_sondes > 0) {
        cJSON *jsn = cJSON_AddArrayToObject(root, "sondes");
        for (int i = 0; i < n_sondes; i++) {
            cJSON *e = cJSON_CreateObject();
            cJSON_AddStringToObject(e, "serial", sondes[i].serial);
            cJSON_AddStringToObject(e, "type", sondes[i].type);
            cJSON_AddNumberToObject(e, "lat", sondes[i].lat);
            cJSON_AddNumberToObject(e, "lon", sondes[i].lon);
            cJSON_AddNumberToObject(e, "alt_m", (int)sondes[i].alt_m);
            cJSON_AddNumberToObject(e, "vel_v", sondes[i].vel_v);
            cJSON_AddNumberToObject(e, "dist_km", (int)sondes[i].dist_km);
            cJSON_AddItemToArray(jsn, e);
        }
    }
    static ship_t *ships;
    if (ships == NULL) {
        ships = heap_caps_malloc(MAX_SHIPS * sizeof(ship_t),
                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    int n_ships = ships != NULL ? ships_get(ships, MAX_SHIPS) : 0;
    if (n_ships > 0) {
        cJSON *jsh = cJSON_AddArrayToObject(root, "ships");
        for (int i = 0; i < n_ships; i++) {
            cJSON *e = cJSON_CreateObject();
            cJSON_AddStringToObject(e, "name", ships[i].name);
            cJSON_AddNumberToObject(e, "mmsi", ships[i].mmsi);
            cJSON_AddNumberToObject(e, "lat", ships[i].lat);
            cJSON_AddNumberToObject(e, "lon", ships[i].lon);
            cJSON_AddNumberToObject(e, "sog_kt", ships[i].sog_kt);
            cJSON_AddNumberToObject(e, "cog", (int)ships[i].cog_deg);
            cJSON_AddNumberToObject(e, "dist_km", (int)ships[i].dist_km);
            cJSON_AddItemToArray(jsh, e);
        }
    }

    cJSON *js = cJSON_AddObjectToObject(root, "stats");
    cJSON_AddNumberToObject(js, "unique_aircraft", s_stats.unique);
    cJSON_AddNumberToObject(js, "max_alt_ft", s_stats.max_alt_ft);
    cJSON_AddNumberToObject(js, "max_gs_kt", (int)s_stats.max_gs_kt);
    cJSON_AddNumberToObject(js, "max_dist_km", (int)s_stats.max_dist_km);
    cJSON_AddStringToObject(js, "max_dist_callsign", s_stats.max_dist_cs);
    cJSON_AddNumberToObject(js, "uptime_min", (int)(esp_timer_get_time() / 60000000LL));
    if (metar_get()[0] != '\0') {
        cJSON_AddStringToObject(js, "metar", metar_get());
    }
    if (settings_get()->taf_enabled && taf_get()[0] != '\0') {
        cJSON_AddStringToObject(js, "taf", taf_get());
    }
    dailystats_to_json(js, "days");
    cJSON_AddStringToObject(js, "version", esp_app_get_description()->version);
    cJSON_AddStringToObject(js, "board", waveshare_lcd_board_name());
    cJSON *jh = cJSON_AddArrayToObject(js, "hours");
    for (int i = 0; i < 24; i++) {
        cJSON_AddItemToArray(jh, cJSON_CreateNumber(s_stats.hours[i]));
    }
    app_stats_t snap;
    flight_stats_get(&snap);
    cJSON *jt = cJSON_AddArrayToObject(js, "top_airlines");
    for (int i = 0; i < snap.top_n; i++) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "code", snap.top[i].code);
        cJSON_AddNumberToObject(e, "n", snap.top[i].n);
        cJSON_AddItemToArray(jt, e);
    }

    cJSON *arr = cJSON_AddArrayToObject(root, "flights");
    for (int i = 0; i < list->count; i++) {
        const aircraft_t *ac = &list->ac[i];
        cJSON *jf = cJSON_CreateObject();
        cJSON_AddStringToObject(jf, "callsign", ac->callsign[0] ? ac->callsign : ac->hex);
        cJSON_AddStringToObject(jf, "hex", ac->hex);
        cJSON_AddStringToObject(jf, "type", ac->type_desc[0] ? ac->type_desc : ac->type_icao);
        cJSON_AddNumberToObject(jf, "alt_ft", ac->on_ground ? 0 : ac->alt_baro_ft);
        cJSON_AddNumberToObject(jf, "gs_kt", (int)ac->gs_kts);
        cJSON_AddNumberToObject(jf, "dist_km", (double)(int)(ac->dist_nm * 1.852f * 10) / 10);
        cJSON_AddStringToObject(jf, "squawk", ac->squawk);
        cJSON_AddNumberToObject(jf, "cls", flight_class(ac));
        cJSON_AddNumberToObject(jf, "spr", flight_sprite(ac));
        if (ac->has_pos) {
            cJSON_AddNumberToObject(jf, "lat", round(ac->lat * 1e5) / 1e5);
            cJSON_AddNumberToObject(jf, "lon", round(ac->lon * 1e5) / 1e5);
            cJSON_AddNumberToObject(jf, "track", (int)ac->track_deg);
            float tlat[12], tlon[12];
            int tn = trails_get(ac->hex, tlat, tlon, 12);
            if (tn >= 2) {
                cJSON *jt2 = cJSON_AddArrayToObject(jf, "trail");
                for (int k = 0; k < tn; k++) {
                    cJSON *pt = cJSON_CreateArray();
                    cJSON_AddItemToArray(pt, cJSON_CreateNumber(round(tlat[k] * 1e4) / 1e4));
                    cJSON_AddItemToArray(pt, cJSON_CreateNumber(round(tlon[k] * 1e4) / 1e4));
                    cJSON_AddItemToArray(jt2, pt);
                }
            }
        }
        if (ac->reg[0]) {
            cJSON_AddStringToObject(jf, "reg", ac->reg);
            const char *cc = reg_country(ac->reg);
            if (cc != NULL) {
                cJSON_AddStringToObject(jf, "cc", cc);
            }
        }

        route_info_t route;
        char airline[NAME_LEN] = "", number[16] = "";
        metadata_lock();
        const route_info_t *cached = routes_get_cached(ac->callsign);
        if (cached) route = *cached;
        char prefix[4] = { ac->callsign[0], ac->callsign[1], ac->callsign[2] };
        const char *name = airlines_override(prefix);
        if (!name && flight_is_airline(ac)) name = airlines_get_cached(prefix);
        if (name) strlcpy(airline, name, sizeof(airline));
        const char *iata = faflight_get_cached(ac->callsign);
        if (iata) strlcpy(number, iata, sizeof(number));
        metadata_unlock();
        const route_info_t *rt = cached ? &route : NULL;
        bool rt_ok = rt != NULL && rt->valid &&
                     (!ac->has_pos ||
                      geo_route_plausible(rt->origin.lat, rt->origin.lon,
                                          rt->destination.lat, rt->destination.lon,
                                          ac->lat, ac->lon));
        if (rt_ok) {
            cJSON *jr = cJSON_AddObjectToObject(jf, "route");
            cJSON_AddStringToObject(jr, "from", rt->origin.iata[0] ? rt->origin.iata : rt->origin.icao);
            cJSON_AddStringToObject(jr, "to", rt->destination.iata[0] ? rt->destination.iata : rt->destination.icao);
            cJSON_AddStringToObject(jr, "from_city", rt->origin.city);
            cJSON_AddStringToObject(jr, "to_city", rt->destination.city);
            cJSON_AddStringToObject(jr, "from_cc", rt->origin.country);
            cJSON_AddStringToObject(jr, "to_cc", rt->destination.country);
            time_t now = time(NULL);
            if (now > 1600000000) {
                char lt[12];
                struct tm tm;
                if (rt->origin.tz_known &&
                    !(tz_home_known() && rt->origin.tz_offset_s == tz_home_offset())) {
                    time_t l = now + rt->origin.tz_offset_s;
                    gmtime_r(&l, &tm);
                    clock_fmt(lt, sizeof(lt), tm.tm_hour, tm.tm_min);
                    cJSON_AddStringToObject(jr, "from_time", lt);
                }
                if (rt->destination.tz_known &&
                    !(tz_home_known() && rt->destination.tz_offset_s == tz_home_offset())) {
                    time_t l = now + rt->destination.tz_offset_s;
                    gmtime_r(&l, &tm);
                    clock_fmt(lt, sizeof(lt), tm.tm_hour, tm.tm_min);
                    cJSON_AddStringToObject(jr, "to_time", lt);
                }
            }
            cJSON_AddNumberToObject(jr, "from_lat", rt->origin.lat);
            cJSON_AddNumberToObject(jr, "from_lon", rt->origin.lon);
            cJSON_AddNumberToObject(jr, "to_lat", rt->destination.lat);
            cJSON_AddNumberToObject(jr, "to_lon", rt->destination.lon);
            cJSON_AddNumberToObject(jr, "progress",
                                    (int)(geo_progress(rt->origin.lat, rt->origin.lon,
                                                       rt->destination.lat, rt->destination.lon,
                                                       ac->lat, ac->lon) * 100));
            if (rt->airline_name[0]) {
                cJSON_AddStringToObject(jf, "airline", rt->airline_name);
            }
        }
        if (!cJSON_GetObjectItem(jf, "airline") && airline[0]) {
            cJSON_AddStringToObject(jf, "airline", airline);
        }
        if (number[0]) cJSON_AddStringToObject(jf, "flight_iata", number);
        if (flight_is_interesting(ac, settings_get()->watch_regs)) {
            cJSON_AddBoolToObject(jf, "interesting", true);
        }
        cJSON_AddItemToArray(arr, jf);
    }

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json != NULL) {
        web_state_publish(json);
        free(json);
    }
}

/* Track mode events: a push (ntfy/webhook) and an on-screen note when the
 * tracked flight takes off and when it lands, so nobody has to watch the
 * screen to know the family is down. Take-off is only announced when the
 * flight was first seen on the ground or not at all (no false "took off"
 * when tracking starts mid-flight). Landing: seen on the ground after
 * being airborne, or lost from coverage while low (under 2500 ft), which
 * is how most arrivals end on ADS-B. */
static void track_events(const char *id, const aircraft_t *ac)
{
    static char s_id[12];
    static bool s_airborne;       /* seen in the air since tracking began */
    static bool s_grounded_first; /* first looks: on the ground / not found */
    static bool s_checked;
    static bool s_landed;
    static int  s_last_alt;
    if (strcmp(s_id, id) != 0) {
        strlcpy(s_id, id, sizeof(s_id));
        s_airborne = s_grounded_first = s_checked = s_landed = false;
        s_last_alt = 0;
    }
    bool in_air = ac != NULL && !ac->on_ground && ac->alt_baro_ft > 0;
    char title[64], msg[160];
    if (!s_checked) {
        s_checked = true;
        s_grounded_first = !in_air;
    }
    if (in_air) {
        if (!s_airborne && s_grounded_first) {
            snprintf(title, sizeof(title), "esp32flight: %s took off", id);
            metadata_lock();
            const route_info_t *rt = routes_get_cached(ac->callsign);
            if (rt != NULL && rt->valid && rt->destination.city[0]) {
                snprintf(msg, sizeof(msg), "%s is in the air, heading for %s (%s).", id,
                         rt->destination.city,
                         rt->destination.iata[0] ? rt->destination.iata : rt->destination.icao);
            } else {
                snprintf(msg, sizeof(msg), "%s is in the air.", id);
            }
            metadata_unlock();
            notify_send(title, msg);
            ui_notice(msg);
        }
        s_airborne = true;
        s_landed = false;
        s_last_alt = ac->alt_baro_ft;
        return;
    }
    bool landed = s_airborne && !s_landed &&
                  ((ac != NULL && ac->on_ground) || (ac == NULL && s_last_alt < 2500));
    if (landed) {
        s_landed = true;
        s_airborne = false;
        s_grounded_first = true;   /* a next leg's take-off counts again */
        snprintf(title, sizeof(title), "esp32flight: %s landed", id);
        snprintf(msg, sizeof(msg), ac != NULL ? "%s has landed." :
                 "%s has landed (lost from coverage on final approach).", id);
        notify_send(title, msg);
        ui_notice(msg);
    }
}

static volatile double s_x_lat, s_x_lon;

static void extras_task(void *arg)
{
    (void)arg;
    for (;;) {
        double lat = s_x_lat, lon = s_x_lon;
        int64_t t0 = esp_timer_get_time();
        extras_poll(lat, lon);
        sky_poll(lat, lon);
        ships_poll(lat, lon);
        airspace_poll(lat, lon);
        int64_t ms = (esp_timer_get_time() - t0) / 1000;
        if (ms > 10000) {
            ESP_LOGI(TAG, "extras cycle took %d ms", (int)ms);
        }
        vTaskDelay(pdMS_TO_TICKS(CONFIG_CANFLIGHT_POLL_SECONDS * 1000));
    }
}

static void extras_task_start(void)
{
    static bool started;
    if (started) {
        return;
    }
    /* stack in PSRAM: internal RAM is scarce, and these modules never
     * write to flash (the airspace store runs in its own task) */
#ifdef APKFLIGHT
    started = xTaskCreate(extras_task, "extras", 10240, NULL, 3, NULL) == pdPASS;
#else
    started = xTaskCreatePinnedToCoreWithCaps(extras_task, "extras", 10240, NULL, 3, NULL,
                                              0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS;
#endif
    if (!started) {
        ESP_LOGE(TAG, "extras task create failed");
    }
}

typedef struct {
    double lat, lon;
    char city[32], station[5];
    int64_t last_weather_ms, last_update_check_ms;
    weather_t wx;
    app_stats_t stats;
    bool located;
} services_t;

#if CONFIG_CANFLIGHT_BOARD_WAVESHARE_P4_86
static TaskHandle_t s_enrichment_task;
static SemaphoreHandle_t s_mail_lock;
static aircraft_list_t *s_pending, *s_work;
static int s_pending_scope;
static bool s_have_pending;
static app_stats_t s_pending_stats;
static weather_t s_latest_weather;
static char s_latest_city[32];
#endif

static bool enrichment_pending(void)
{
#if CONFIG_CANFLIGHT_BOARD_WAVESHARE_P4_86
    if (s_enrichment_task) {
        xSemaphoreTake(s_mail_lock, portMAX_DELAY);
        bool pending = s_have_pending;
        xSemaphoreGive(s_mail_lock);
        return pending;
    }
#endif
    return false;
}

static void enrich_flights(const aircraft_list_t *list, int in_rad_count)
{
    int top = list->count < ROUTE_LOOKUP_TOP_N ? list->count : ROUTE_LOOKUP_TOP_N;
    int lookups = 0;
    char selected[ICAO_HEX_LEN];
    metadata_lock();
    ui_selected_hex(selected, sizeof(selected));
    metadata_unlock();
    int first = -1;
    for (int i = 0; i < top; i++) {
        if (selected[0] && !strcmp(list->ac[i].hex, selected)) first = i;
    }
    /* Selection first, then the nearest rows. The original ordering is
     * retained for the billed lookup and the UI. */
    for (int k = -1; k < top && lookups < MAX_ROUTE_LOOKUPS_PER_CYCLE; k++) {
        int i = k < 0 ? first : k;
        if (i < 0 || (k >= 0 && i == first)) continue;
        const aircraft_t *a = &list->ac[i];
        if (!a->callsign[0]) continue;
        routes_revalidate(a->callsign, a->lat, a->lon, a->has_pos,
                          a->track_deg, a->gs_kts, a->baro_rate_fpm);
        if (routes_get_cached(a->callsign)) continue;
        if (lookups) vTaskDelay(pdMS_TO_TICKS(250));
        routes_fetch(a->callsign, a->lat, a->lon, a->has_pos,
                     a->track_deg, a->gs_kts, a->baro_rate_fpm);
        lookups++;
        if (enrichment_pending()) break;
    }

    /* Airline full names for prefixes the route DBs didn't name */
    int alookups = 0;
    for (int i = 0; i < top; i++) {
        const char *cs = list->ac[i].callsign;
        if (!flight_is_airline(&list->ac[i])) {
            continue;
        }
        const route_info_t *rt = routes_get_cached(cs);
        if (rt != NULL && rt->valid && rt->airline_name[0]) {
            continue;
        }
        char code[4] = { cs[0], cs[1], cs[2], '\0' };
        if (airlines_get_cached(code) == NULL) {
            airlines_fetch(code);
            if (++alookups >= 2 || enrichment_pending()) {
                break;
            }
        }
    }

    /* Commercial flight numbers, when a FlightAware key is set.
     * Every AeroAPI call is billed (#37): at most one per cycle,
     * only for the aircraft the user is looking at or one of the
     * three nearest airliners, never while the screen is dark,
     * and only inside the monthly budget faflight paces. */
    if (!enrichment_pending() && faflight_can_fetch() && !ui_screen_dark()) {
        char selhex[ICAO_HEX_LEN];
        metadata_lock();
        ui_selected_hex(selhex, sizeof(selhex));
        metadata_unlock();
        int pick = -1;
        for (int i = 0; i < in_rad_count && selhex[0]; i++) {
            if (strcmp(list->ac[i].hex, selhex) == 0) {
                if (flight_is_airline(&list->ac[i]) &&
                    faflight_get_cached(list->ac[i].callsign) == NULL) {
                    pick = i;
                }
                break;
            }
        }
        for (int i = 0, n = 0; pick < 0 && i < in_rad_count && n < 3; i++) {
            if (!flight_is_airline(&list->ac[i])) {
                continue;
            }
            n++;
            if (faflight_get_cached(list->ac[i].callsign) == NULL) {
                pick = i;
            }
        }
        if (pick >= 0) {
            faflight_fetch(list->ac[pick].callsign);
        }
    }
}

static void refresh_services(services_t *job)
{
    if (!job->located) {
        job->located = true;
        if (!job->city[0]) geocode_reverse(job->lat, job->lon, job->city, sizeof(job->city));
        int offset;
        if (tz_offset_for("HOME", job->lat, job->lon, &offset)) tz_set_home_offset(offset);
    }
    int64_t tick_ms = esp_timer_get_time() / 1000;
    if (job->last_update_check_ms < 0 || tick_ms - job->last_update_check_ms > 24LL * 3600 * 1000) {
        check_updates();
        job->last_update_check_ms = tick_ms;
    }
    /* Weather for the header, refreshed every 15 min */
    int64_t now_ms = esp_timer_get_time() / 1000;
    if (job->last_weather_ms < 0 || now_ms - job->last_weather_ms > 15 * 60 * 1000) {
        bool wx_fetched = weather_fetch(job->lat, job->lon, &job->wx) == ESP_OK;
        if (wx_fetched) {
            /* Daylight saving: the home offset was only looked up at
             * boot, so the clock stayed an hour off after the change
             * until a restart. The weather answer carries today's
             * offset; follow it within 15 min. */
            if (job->wx.has_offset &&
                (!tz_home_known() || job->wx.utc_offset_s != tz_home_offset())) {
                ESP_LOGI(TAG, "home UTC offset now %d s", job->wx.utc_offset_s);
                tz_set_home_offset(job->wx.utc_offset_s);
            }
            char wbuf[96];
            bool fahr = settings_get()->temp_f;
            float temp = fahr ? job->wx.temp_c * 9.0f / 5.0f + 32.0f : job->wx.temp_c;
            /* wind before the description so truncation trims words, not data */
            snprintf(wbuf, sizeof(wbuf), "%s %.0f\xC2\xB0%s  \xEF\x9C\xAE %s %.0f  %s",
                     weather_icon_str(job->wx.code), (double)temp, fahr ? "F" : "C",
                     job->wx.wind_dir_deg >= 0 ? lang_compass(job->wx.wind_dir_deg) : "",
                     (double)job->wx.wind_kmh, lang_weather_desc(job->wx.code));
            if (lvgl_port_lock(1000)) {
                ui_set_weather(wbuf);
                lvgl_port_unlock();
            }
        }
        if (job->station[0] != '\0') {
            metar_fetch(job->station);
            if (settings_get()->taf_enabled) {
                taf_fetch(job->station);
            }
        }
        time_t dnow = time(NULL);
        if (dnow > 1600000000) {
            time_t l = dnow + (tz_home_known() ? tz_home_offset() : 0);
            struct tm tm;
            gmtime_r(&l, &tm);
            char date[24];
            snprintf(date, sizeof(date), "%04d-%02d-%02d",
                     (tm.tm_year + 1900) % 10000, (tm.tm_mon + 1) % 100,
                     tm.tm_mday % 100);
            dailystats_update(date, job->stats.unique, job->stats.max_alt_ft,
                              (int)job->stats.max_gs_kt, (int)job->stats.max_dist_km);
        }
        /* a failed fetch (Wi-Fi blip, API hiccup) retries in 2 min
         * instead of leaving the header without weather for 15 */
        job->last_weather_ms = wx_fetched ? now_ms : now_ms - 13 * 60 * 1000;
    }
}

#if CONFIG_CANFLIGHT_BOARD_WAVESHARE_P4_86
static void enrichment_task(void *arg)
{
    services_t *job = arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        xSemaphoreTake(s_mail_lock, portMAX_DELAY);
        if (!s_have_pending) {
            xSemaphoreGive(s_mail_lock);
            continue;
        }
        aircraft_list_t *swap = s_work;
        s_work = s_pending;
        s_pending = swap;
        int scope = s_pending_scope;
        job->stats = s_pending_stats;
        s_have_pending = false;
        xSemaphoreGive(s_mail_lock);

        int64_t start = esp_timer_get_time();
        enrich_flights(s_work, scope);
        metadata_lock();
        ui_refresh_metadata();
        metadata_unlock();
        refresh_services(job);
        xSemaphoreTake(s_mail_lock, portMAX_DELAY);
        s_latest_weather = job->wx;
        strlcpy(s_latest_city, job->city, sizeof(s_latest_city));
        xSemaphoreGive(s_mail_lock);
        ESP_LOGD(TAG, "enrichment and services %d ms",
                 (int)((esp_timer_get_time() - start) / 1000));
    }
}

static void start_enrichment(services_t *job)
{
    s_pending = heap_caps_calloc(1, sizeof(*s_pending), MALLOC_CAP_SPIRAM);
    s_work = heap_caps_calloc(1, sizeof(*s_work), MALLOC_CAP_SPIRAM);
    s_mail_lock = xSemaphoreCreateMutex();
    if (s_mail_lock && s_work && s_pending &&
        xTaskCreatePinnedToCore(enrichment_task, "flight_meta", 10240, job, 3,
                                &s_enrichment_task, 0) == pdPASS) return;
    free(s_pending);
    free(s_work);
    if (s_mail_lock) vSemaphoreDelete(s_mail_lock);
    s_enrichment_task = NULL;
    ESP_LOGW(TAG, "No enrichment worker, falling back to serial lookups");
}
#endif

static int scoped_count(const aircraft_list_t *list, int radius_nm, bool tracking)
{
    if (tracking) return list->count;
    int n = 0;
    while (n < list->count && list->ac[n].dist_nm <= radius_nm) n++;
    return n;
}

static void filter_airport(aircraft_list_t *list, const settings_t *cfg)
{
    const char *apt = cfg->filter_airport;
    if (!apt[0]) return;
    int w = 0;
    metadata_lock();
    for (int i = 0; i < list->count; i++) {
        const route_info_t *rt = routes_get_cached(list->ac[i].callsign);
        bool match = rt && rt->valid &&
            (!strcasecmp(rt->origin.icao, apt) || !strcasecmp(rt->origin.iata, apt) ||
             !strcasecmp(rt->destination.icao, apt) || !strcasecmp(rt->destination.iata, apt));
        if (match != cfg->filter_apt_exclude) list->ac[w++] = list->ac[i];
    }
    metadata_unlock();
    list->count = w;
}

#if CONFIG_CANFLIGHT_BOARD_WAVESHARE_P4_86
/* Coalesce fast merges into one redraw. If an optional source stalls,
 * show primary positions once and let the final list fill in the gaps.
 * UI lock protects the staged copy, the timer, and cancellation. */
static aircraft_list_t *s_preview;
static lv_timer_t *s_preview_timer;

static void preview_cb(lv_timer_t *timer)
{
    lv_timer_pause(timer);
    char selected[ICAO_HEX_LEN];
    ui_selected_hex(selected, sizeof(selected));
    /* Preserve a tapped aircraft that only the secondary feed sees. */
    if (selected[0]) {
        int i = 0;
        while (i < s_preview->count && strcmp(selected, s_preview->ac[i].hex)) i++;
        if (i == s_preview->count) return;
    }
    ui_update(s_preview);
}

static void stage_preview(const aircraft_list_t *primary)
{
    if (settings_get()->filter_airport[0]) return;
    if (!s_preview) s_preview = heap_caps_malloc(sizeof(*s_preview), MALLOC_CAP_SPIRAM);
    if (!s_preview || !lvgl_port_lock(50)) return;
    *s_preview = *primary;
    if (!s_preview_timer) s_preview_timer = lv_timer_create(preview_cb, 350, NULL);
    if (s_preview_timer) {
        lv_timer_reset(s_preview_timer);
        lv_timer_resume(s_preview_timer);
    }
    lvgl_port_unlock();
}
#else
#define stage_preview NULL
#endif

static void flight_task(void *arg)
{
    if (settings_get()->wifi_ssid[0]) {
        set_status(L()->connecting);
    } else {
        char sbuf[64];
        snprintf(sbuf, sizeof(sbuf), L()->setup_wifi, LV_SYMBOL_SETTINGS);
        set_status(sbuf);
    }
    while (!wifi_mgr_wait_connected(10000)) {
        if (settings_get()->wifi_ssid[0]) {
            int r = wifi_mgr_last_reason();
            const char *hint = NULL;
            if (r == 201) {
                hint = L()->wifi_no_ap;
            } else if (r == 2 || r == 3 || r == 15 || r == 204 || r == 205) {
                hint = L()->wifi_badpass;
            }
            char sbuf[96];
            if (hint != NULL) {
                snprintf(sbuf, sizeof(sbuf), "%s (%s)", L()->connecting, hint);
            } else {
                strlcpy(sbuf, L()->connecting, sizeof(sbuf));
            }
            set_status(sbuf);
        }
    }

    esp_sntp_config_t sntp_cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    esp_netif_sntp_init(&sntp_cfg);

    set_status(L()->locating);
    double lat = 0, lon = 0;
    char city[32] = "";
    while (geolocate_get(&lat, &lon, city, sizeof(city)) != ESP_OK) {
        set_status(L()->geo_retry);
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
    if (lvgl_port_lock(1000)) {
        ui_set_home(lat, lon);
        lvgl_port_unlock();
    }
    airspace_preload(lat, lon);   /* stored outlines show at once */

    static services_t services = { .last_weather_ms = -1, .last_update_check_ms = -1 };
    services.lat = lat;
    services.lon = lon;
    strlcpy(services.city, city, sizeof(services.city));
    airports_nearest(lat, lon, services.station);
    bool async = false;
#if CONFIG_CANFLIGHT_BOARD_WAVESHARE_P4_86
    start_enrichment(&services);
    obslog_start();
    notify_start();
    async = s_enrichment_task != NULL;
#endif

    mqtt_pub_start();

    char status[96];
    aircraft_list_t *list = calloc(1, sizeof(aircraft_list_t));
    if (list == NULL) {
        set_status("out of memory");
        vTaskDelete(NULL);
        return;
    }

    int radius_nm = settings_get()->radius_nm;
    int consecutive_failures = 0;
    /* Defer optional requests until after first positions or three dry runs. */
    bool primed = false;
    int fetch_attempts = 0;
    static weather_t wx;
#ifdef APKFLIGHT
    /* App build applies settings live (no restart): re-resolve location and
     * radius whenever the settings screen saves. */
    extern unsigned apk_settings_gen(void);
    unsigned cfg_gen = apk_settings_gen();
#endif
    while (true) {
        int64_t tick_ms = esp_timer_get_time() / 1000;
        static int64_t previous_poll;
        if (previous_poll) ESP_LOGD(TAG, "poll interval %d ms", (int)(tick_ms - previous_poll));
        previous_poll = tick_ms;
#ifdef APKFLIGHT
        /* App in the background: no network at all until it is back on
         * screen (no traffic, no billed lookups, no battery drain). */
        extern volatile bool g_app_background;
        if (g_app_background) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        if (apk_settings_gen() != cfg_gen) {
            cfg_gen = apk_settings_gen();
            double nlat = lat, nlon = lon;
            char ncity[32] = "";
            if (geolocate_get(&nlat, &nlon, ncity, sizeof(ncity)) == ESP_OK) {
                lat = nlat;
                lon = nlon;
                if (ncity[0] == '\0') {
                    geocode_reverse(nlat, nlon, ncity, sizeof(ncity));
                }
                if (ncity[0]) {
                    strlcpy(city, ncity, sizeof(city));
                }
                int off;
                char tzkey[12];   /* fresh key per change: skip the tz cache */
                snprintf(tzkey, sizeof(tzkey), "HOME%u", cfg_gen);
                if (tz_offset_for(tzkey, lat, lon, &off)) {
                    tz_set_home_offset(off);
                }
                if (lvgl_port_lock(1000)) {
                    ui_set_home(lat, lon);
                    lvgl_port_unlock();
                }
                services.lat = lat;
                services.lon = lon;
                strlcpy(services.city, city, sizeof(services.city));
                airports_nearest(lat, lon, services.station);
                services.last_weather_ms = -1;   /* refresh weather for the new spot */
            }
            radius_nm = settings_get()->radius_nm;
            services.last_weather_ms = -1;
        }
#endif
        /* A wide area over a busy region can outgrow the download buffer
         * (the reply gets cut and fails to parse); then fall back to the
         * plain radius for 30 minutes instead of showing an empty sky. */
        static int64_t s_wide_off_until_ms;
        bool wide = settings_get()->wide_traffic && tick_ms >= s_wide_off_until_ms;
        float scale = 2.15f;
#if CONFIG_CANFLIGHT_BOARD_WAVESHARE_P4_86
        if (wide && lvgl_port_lock(100)) {
            scale = ui_traffic_scale();
            lvgl_port_unlock();
        }
#endif
        int fetch_radius_nm = wide ? (int)ceilf(radius_nm * scale) : radius_nm;
        if (fetch_radius_nm > 250) {
            fetch_radius_nm = 250;
        }
        if (fetch_radius_nm < radius_nm) {
            fetch_radius_nm = radius_nm;
        }
        esp_err_t err = ESP_FAIL;
        /* Track mode (one flight anywhere, e.g. family on board): when it
         * is in the air the screen shows only that flight, otherwise the
         * normal sky with a note in the header. A miss is re-asked once a
         * minute, not every cycle. */
        static int64_t s_track_next_ms;
        static bool s_track_found;
        bool tracking = false;
        {
            const settings_t *tc = settings_get();
            if (tc->track_on && tc->track_id[0] != '\0') {
                if (tick_ms >= s_track_next_ms || s_track_found) {
                    aircraft_t tac;
                    s_track_found = flight_fetch_track(tc->track_id, lat, lon, &tac) == ESP_OK;
                    if (s_track_found) {
                        list->fetched_at_ms = esp_timer_get_time() / 1000;
                        list->ac[0] = tac;
                        list->count = 1;
                        err = ESP_OK;
                    } else {
                        s_track_next_ms = tick_ms + 60000;
                    }
                    track_events(tc->track_id, s_track_found ? &tac : NULL);
                }
                tracking = s_track_found;
            } else {
                s_track_found = false;
                s_track_next_ms = 0;
            }
        }
        if (!tracking) {
            err = flight_fetch_nearby(lat, lon, fetch_radius_nm, list, stage_preview);
            if ((err == ESP_ERR_NO_MEM || err == ESP_ERR_INVALID_RESPONSE) &&
                fetch_radius_nm > radius_nm) {
                err = flight_fetch_nearby(lat, lon, radius_nm, list, stage_preview);
                if (err == ESP_OK) {
                    ESP_LOGW(TAG, "wide fetch (%d nm) failed, %d nm works: wide traffic off for 30 min",
                             fetch_radius_nm, radius_nm);
                    s_wide_off_until_ms = tick_ms + 30 * 60 * 1000;
                    fetch_radius_nm = radius_nm;
                }
            }
        }
#if CONFIG_CANFLIGHT_BOARD_WAVESHARE_P4_86
        if (s_preview_timer && lvgl_port_lock(-1)) {
            lv_timer_pause(s_preview_timer);
            lvgl_port_unlock();
        }
#endif
        fetch_attempts++;
        if (!primed && (err == ESP_OK || fetch_attempts >= 3)) {
            primed = true;   /* don't starve weather forever on a bad link */
            if (lvgl_port_lock(1000)) {
                ui_prewarm_ambient();
                lvgl_port_unlock();
            }
        }
        if (err == ESP_OK) {
            consecutive_failures = 0;

            const settings_t *cfg = settings_get();
            if (!tracking && (cfg->hide_ground ||
                (cfg->show_classes & FCLS_ALL_MASK) != FCLS_ALL_MASK)) {
                int w = 0;
                for (int i = 0; i < list->count; i++) {
                    const aircraft_t *ac = &list->ac[i];
                    if (cfg->hide_ground && ac->on_ground) {
                        continue;
                    }
                    if (!(cfg->show_classes & (1u << flight_class(ac)))) {
                        continue;
                    }
                    list->ac[w++] = *ac;
                }
                list->count = w;
            }

            /* Resolve routes even for currently hidden flights, otherwise
             * an include-only airport filter never discovers new matches. */
            int scope = scoped_count(list, radius_nm, tracking);
#if CONFIG_CANFLIGHT_BOARD_WAVESHARE_P4_86
            if (async) {
                xSemaphoreTake(s_mail_lock, portMAX_DELAY);
                s_have_pending = false;
                *s_pending = *list;
                s_pending_scope = scope;
                wx = s_latest_weather;
                if (s_latest_city[0]) strlcpy(city, s_latest_city, sizeof(city));
                xSemaphoreGive(s_mail_lock);
            }
#endif
            if (!async) {
                bool missing = false;
                for (int i = 0; i < list->count && !missing; i++) {
                    const char *cs = list->ac[i].callsign;
                    missing = cs[0] && !routes_get_cached(cs);
                }
                if (!cfg->filter_airport[0] && missing && lvgl_port_lock(1000)) {
                    ui_update(list);
                    lvgl_port_unlock();
                }
                enrich_flights(list, scope);
            }
            if (!tracking) filter_airport(list, cfg);
            int full_count = list->count;
            int in_rad_count = scoped_count(list, radius_nm, tracking);
#if CONFIG_CANFLIGHT_BOARD_WAVESHARE_P4_86
            /* Approach geometry is CPU work, never do it during a tap. */
            for (int i = 0; i < in_rad_count; i++) {
                aircraft_t *a = &list->ac[i];
                if (a->has_pos) runways_approach(a->lat, a->lon, a->track_deg,
                    a->alt_baro_ft, a->baro_rate_fpm, a->gs_kts, a->approach,
                    sizeof(a->approach), &a->approach_eta);
            }
#endif
            /* Trails and map sprites see the full visible screen; stats,
             * alerts, status count, web list, and MQTT stay scoped to radius_nm. */
            if (lvgl_port_lock(-1)) {
                trails_update(list);
                lvgl_port_unlock();
            }

            list->count = in_rad_count;
            stats_update(list);

            const aircraft_t *emergency = find_emergency(list);
            if (emergency != NULL) {
                maybe_notify_emergency(emergency);
            }
            maybe_notify_cpa(list, lat, lon);
            if (emergency != NULL) {
                snprintf(status, sizeof(status), LV_SYMBOL_WARNING " %s squawk %s!",
                         emergency->callsign[0] ? emergency->callsign : emergency->hex,
                         emergency->squawk);
            } else if (tracking) {
                snprintf(status, sizeof(status), L()->track_fmt,
                         settings_get()->track_id, (int)(list->ac[0].dist_nm * 1.852f));
            } else if (settings_get()->track_on && settings_get()->track_id[0]) {
                snprintf(status, sizeof(status), L()->track_wait_fmt,
                         settings_get()->track_id, list->count);
            } else {
                snprintf(status, sizeof(status), L()->status_fmt,
                         city[0] ? city : "home", list->count,
                         (int)(radius_nm * 1.852));
            }
            list->count = full_count;
            if (lvgl_port_lock(2000)) {
                ui_set_status_alert(emergency != NULL);
                ui_set_status(status);
                ui_update(list);
                lvgl_port_unlock();
                ESP_LOGI(TAG, "positions: %d aircraft in %d ms (%s, %d NM)",
                         full_count, (int)(esp_timer_get_time() / 1000 - tick_ms),
                         tracking ? "tracked" : "nearby", tracking ? 0 : fetch_radius_nm);
            } else {
                ESP_LOGW(TAG, "positions skipped: UI busy");
            }
            list->count = in_rad_count;
            publish_web_state(list, &wx, lat, lon, city, radius_nm);

            /* Home Assistant state. FlightAware usage rides along so the
             * monthly calls and their estimated cost show up as sensors. */
            char mq[256];
            int fa_used, fa_limit;
            faflight_usage(&fa_used, &fa_limit);
            if (list->count > 0) {
                const aircraft_t *n0 = &list->ac[0];
                snprintf(mq, sizeof(mq),
                         "{\"nearest\":\"%s\",\"nearest_km\":%.1f,"
                         "\"count\":%d,\"unique\":%d,"
                         "\"fa_calls\":%d,\"fa_cost\":%.2f}",
                         n0->callsign[0] ? n0->callsign : n0->hex,
                         n0->dist_nm * 1.852, list->count, s_stats.unique,
                         fa_used, fa_used * FA_COST_PER_CALL);
            } else {
                snprintf(mq, sizeof(mq),
                         "{\"nearest\":\"none\",\"nearest_km\":0,"
                         "\"count\":0,\"unique\":%d,"
                         "\"fa_calls\":%d,\"fa_cost\":%.2f}", s_stats.unique,
                         fa_used, fa_used * FA_COST_PER_CALL);
            }
            list->count = full_count;
            mqtt_pub_state(mq);
        } else {
            consecutive_failures++;
            ESP_LOGW(TAG, "fetch failed (%s), %d in a row",
                     esp_err_to_name(err), consecutive_failures);
            if (consecutive_failures >= 3) {
                set_status(L()->no_data);
            }
        }

        if (primed) {
            /* the optional layers run in their own task: their first
             * fetches (ISS elements, sondes, satellites) took 90 s on an
             * S3 and the planes stood still meanwhile */
#if CONFIG_CANFLIGHT_BOARD_WAVESHARE_P4_86
            if (async) {
                xSemaphoreTake(s_mail_lock, portMAX_DELAY);
                if (err != ESP_OK) {
                    s_pending->count = 0;
                    s_pending_scope = 0;
                }
                flight_stats_get(&s_pending_stats);
                s_have_pending = true;
                xSemaphoreGive(s_mail_lock);
                xTaskNotifyGive(s_enrichment_task);
            } else
#endif
            {
                flight_stats_get(&services.stats);
                refresh_services(&services);
                wx = services.wx;
                strlcpy(city, services.city, sizeof(city));
            }
            s_x_lat = lat;
            s_x_lon = lon;
            extras_task_start();
        }

        int64_t now = esp_timer_get_time() / 1000;
        int wait = poll_wait_ms(tick_ms, now, CONFIG_CANFLIGHT_POLL_SECONDS * 1000);
        vTaskDelay(pdMS_TO_TICKS(wait));
    }
}

void flight_task_start(void)
{
    BaseType_t ok = xTaskCreatePinnedToCore(flight_task, "flight_task", 8192, NULL, 4, NULL, 0);
    if (ok != pdPASS) {
        /* Without this task the radar silently shows "waiting for aircraft"
         * forever - make the failure loud (seen on 480x272 bring-up: large
         * bounce buffers fragmented internal RAM below the 8 KB stack). */
        ESP_LOGE("flight", "flight_task create FAILED (largest free block %u B)",
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        set_status("out of memory - flight task dead");
    }
}
