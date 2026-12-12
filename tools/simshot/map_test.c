/* Drive LVGL's actual buttons while the previous render is in flight. */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "app_port.h"
#include "tilemap.h"
#include "ui_map.h"

static tile_job_fn queued;
static lv_obj_t *overlay, *plus;
static int renders;
static double initial_span;
static bool testing;

bool __real_tilemap_submit_visible(tile_job_fn job);
bool __wrap_tilemap_submit_visible(tile_job_fn job)
{
    if (!testing) return __real_tilemap_submit_visible(job);
    assert(!queued);
    queued = job;
    return true;
}

static lv_obj_t *button(const char *icon)
{
    for (int i = 0; i < lv_obj_get_child_cnt(overlay); i++) {
        lv_obj_t *obj = lv_obj_get_child(overlay, i);
        if (lv_obj_check_type(obj, &lv_btn_class) &&
            !strcmp(lv_label_get_text(lv_obj_get_child(obj, 0)), icon)) return obj;
    }
    return NULL;
}

bool __real_tilemap_render(uint16_t *, int, int, double, double, double, double, tile_view_t *);
bool __wrap_tilemap_render(uint16_t *dst, int w, int h, double south, double north,
                           double west, double east, tile_view_t *view)
{
    if (!testing) return __real_tilemap_render(dst, w, h, south, north, west, east, view);
    if (++renders == 1) {
        initial_span = north - south;
        lvgl_port_lock(-1);
        for (int i = 0; i < 3; i++) lv_event_send(plus, LV_EVENT_CLICKED, NULL);
        lvgl_port_unlock();
    } else {
        assert(fabs((north - south) * 8 - initial_span) < 1e-7);
    }
    memset(dst, 0, (size_t)w * h * 2);
    *view = (tile_view_t){.w = w, .h = h, .z = 1};
    return true;
}

void test_map_gestures(const aircraft_t *ac)
{
    lvgl_port_lock(-1);
    testing = true;
    ui_map_open(ac, NULL);
    overlay = lv_obj_get_child(lv_scr_act(), -1);
    plus = button(LV_SYMBOL_PLUS);
    assert(plus);
    lvgl_port_unlock();
    for (int n = 0; n < 2; n++) {
        tile_job_fn job = queued;
        assert(job);
        queued = NULL;
        job();
    }
    lvgl_port_lock(-1);
    assert(renders == 2 && !queued && button(LV_SYMBOL_PLUS) == plus);
    lv_event_send(button(LV_SYMBOL_CLOSE), LV_EVENT_CLICKED, NULL);
    testing = false;
    lvgl_port_unlock();
    puts("map: three rapid zoom taps, one replacement render, controls retained");
}
