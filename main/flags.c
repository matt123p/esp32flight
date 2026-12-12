#include "flags.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include "esp_heap_caps.h"

#if CONFIG_CANFLIGHT_BOARD_WAVESHARE_P4_86
#include "lvgl_port.h"
#include "logos.h"
#include "extra/libs/png/lodepng.h"
#include <errno.h>
#include <stdlib.h>

/* ISO codes index permanent descriptors so live images never point at
 * an evicted PNG. Only the worker performs SPIFFS reads and decoding. */
static lv_img_dsc_t *s_flags[26 * 26];
static bool s_absent[26 * 26];
static uint32_t s_generation;

uint32_t flags_generation(void) { return s_generation; }

int flags_width(const lv_img_dsc_t *dsc)
{
    return dsc ? dsc->header.w : 30;
}

static int flag_index(const char *cc)
{
    if (!cc || strlen(cc) != 2) return -1;
    int a = tolower((unsigned char)cc[0]) - 'a';
    int b = tolower((unsigned char)cc[1]) - 'a';
    return (unsigned)a < 26 && (unsigned)b < 26 ? a * 26 + b : -1;
}

const lv_img_dsc_t *flags_get(const char *cc)
{
    int i = flag_index(cc);
    if (i < 0) return NULL;
    if (!s_flags[i] && !s_absent[i]) {
        char key[4] = { 'a' + i / 26, 'a' + i % 26 };
        logo_fetch_want(key);
    }
    return s_flags[i];
}

void flags_load(const char *cc)
{
    int i = flag_index(cc);
    if (i < 0 || s_flags[i] || s_absent[i]) return;
    char path[40];
    snprintf(path, sizeof(path), "/assets/flags/%.2s.png", cc);
    FILE *f = fopen(path, "rb");
    if (!f) {
        if (errno == ENOENT && lvgl_port_lock(-1)) {
            s_absent[i] = true;
            lvgl_port_unlock();
        }
        return;
    }
    uint8_t *png = heap_caps_malloc(8192, MALLOC_CAP_SPIRAM);
    size_t len = png ? fread(png, 1, 8192, f) : 0;
    fclose(f);
    unsigned w, h;
    uint8_t *rgba = NULL;
    if (len < 24 || lodepng_decode32(&rgba, &w, &h, png, len) || !w || !h || w > 128 || h > 128) {
        free(png);
        free(rgba);
        return;
    }
    free(png);
    lv_img_dsc_t *d = heap_caps_calloc(1, sizeof(*d) + w * h * 3, MALLOC_CAP_SPIRAM);
    if (d) {
        uint8_t *pixels = (uint8_t *)(d + 1);
        for (unsigned j = 0; j < w * h; j++) {
            const uint8_t *p = rgba + j * 4;
            lv_color_t c = lv_color_make(p[0], p[1], p[2]);
            memcpy(pixels + 3*j, &c, 2);
            pixels[3*j + 2] = p[3];
        }
        d->header.cf = LV_IMG_CF_TRUE_COLOR_ALPHA;
        d->header.w = w;
        d->header.h = h;
        d->data = pixels;
        d->data_size = w * h * 3;
        if (lvgl_port_lock(-1)) {
            s_flags[i] = d;
            s_generation++;
            lvgl_port_unlock();
        } else free(d);
    }
    free(rgba);
}
#else
#define FLAG_CACHE_SIZE 24

typedef struct {
    char         cc[3];
    uint8_t     *data;
    lv_img_dsc_t dsc;
    uint32_t     last_used;
    bool         used;
} flag_entry_t;

static flag_entry_t s_cache[FLAG_CACHE_SIZE];
static uint32_t s_tick;

/* Flags are raw PNG blobs (the LVGL decoder reads dimensions at draw time,
 * so dsc->header.w is zero). Aspect ratios differ per country; layout code
 * needs the real width, read from the PNG IHDR chunk. */
int flags_width(const lv_img_dsc_t *dsc)
{
    if (dsc == NULL || dsc->data == NULL || dsc->data_size < 24) {
        return 30;
    }
    const uint8_t *d = dsc->data;
    int w = (d[16] << 24) | (d[17] << 16) | (d[18] << 8) | d[19];
    return w > 0 && w < 128 ? w : 30;
}

const lv_img_dsc_t *flags_get(const char *cc)
{
    if (cc == NULL || strlen(cc) != 2) {
        return NULL;
    }
    char lc[3] = { (char)tolower((unsigned char)cc[0]),
                   (char)tolower((unsigned char)cc[1]), '\0' };

    s_tick++;
    for (int i = 0; i < FLAG_CACHE_SIZE; i++) {
        if (s_cache[i].used && strcmp(s_cache[i].cc, lc) == 0) {
            s_cache[i].last_used = s_tick;
            return &s_cache[i].dsc;
        }
    }

    char path[40];
    snprintf(path, sizeof(path), "/assets/flags/%s.png", lc);
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0 || size > 8 * 1024) {
        fclose(f);
        return NULL;
    }

    uint8_t *data = heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
    if (data == NULL) {
        fclose(f);
        return NULL;
    }
    size_t rd = fread(data, 1, size, f);
    fclose(f);
    if (rd != (size_t)size) {
        free(data);
        return NULL;
    }

    int slot = 0;
    uint32_t oldest = UINT32_MAX;
    for (int i = 0; i < FLAG_CACHE_SIZE; i++) {
        if (!s_cache[i].used) {
            slot = i;
            break;
        }
        if (s_cache[i].last_used < oldest) {
            oldest = s_cache[i].last_used;
            slot = i;
        }
    }
    if (s_cache[slot].used && s_cache[slot].data != NULL) {
        free(s_cache[slot].data);
    }

    flag_entry_t *e = &s_cache[slot];
    memset(e, 0, sizeof(*e));
    strlcpy(e->cc, lc, sizeof(e->cc));
    e->data = data;
    e->used = true;
    e->last_used = s_tick;
    /* Raw PNG bytes; LVGL's PNG decoder reads dimensions from the header. */
    e->dsc.header.always_zero = 0;
    e->dsc.header.cf = LV_IMG_CF_RAW_ALPHA;
    e->dsc.data = e->data;
    e->dsc.data_size = size;
    return &e->dsc;
}

#endif
