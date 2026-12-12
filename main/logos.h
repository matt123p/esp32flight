#pragma once

#include "esp_err.h"
#include "lvgl.h"

/* Mount the "assets" SPIFFS partition (airline logo PNGs). */
esp_err_t logos_init(void);

/* Return an LVGL image descriptor for /assets/logos/<ICAO>.png, or NULL if
 * missing. Descriptors are cached; pointers stay valid until evicted from a
 * small LRU, so set on an lv_img promptly after lookup. */
const lv_img_dsc_t *logos_get(const char *airline_icao);
const lv_img_dsc_t *logos_get_versioned(const char *airline_icao, uint32_t *revision);

/* Bumped whenever a logo lands in the RAM cache: the UI polls it cheaply
 * and repaints the list as soon as fresh logos arrive. */
uint32_t logos_generation(void);

/* Enqueue a zero-padded four-byte code for the image worker. */
void logo_fetch_want(const char *icao);
