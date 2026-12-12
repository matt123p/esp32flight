#pragma once

#include "esp_err.h"
#include "flight_model.h"

/* Called once before slow optional requests, with a borrowed, sorted list.
 * Pass NULL for a single final result. */
typedef void (*flight_preview_fn)(const aircraft_list_t *primary);
esp_err_t flight_fetch_nearby(double lat, double lon, int radius_nm, aircraft_list_t *out,
                              flight_preview_fn preview);

/* Track mode: find one flight anywhere in the world by callsign,
 * registration or ICAO hex (adsb.lol, adsb.fi fallback). Distance and
 * bearing are filled in from lat/lon; no filters apply. ESP_ERR_NOT_FOUND
 * when it is not airborne / not seen right now. */
esp_err_t flight_fetch_track(const char *id, double lat, double lon, aircraft_t *out);

/* Airline-shaped traffic heuristic (AAA123 callsign + non-light category). */
bool flight_is_airline(const aircraft_t *ac);

/* Coarse class for the user filter / list markers. */
flight_class_t flight_class(const aircraft_t *ac);

/* Map-marker sprite: the class, refined by the ADS-B emitter category so
 * balloons and UAVs do not masquerade as gliders. */
typedef enum {
    FSPR_PLANE = 0, FSPR_SMALL, FSPR_HELI, FSPR_MIL,
    FSPR_GLIDER, FSPR_BALLOON, FSPR_DRONE
} flight_sprite_t;
flight_sprite_t flight_sprite(const aircraft_t *ac);
