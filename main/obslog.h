#pragma once

#include "flight_model.h"

/* Observation log: one line per unique aircraft spotted, kept in SPIFFS.
 * Survives OTA updates (assets partition is untouched). */
#if CONFIG_CANFLIGHT_BOARD_WAVESHARE_P4_86
void obslog_start(void);
void obslog_alert(const char *title, const char *message);
#endif
void obslog_append(const aircraft_t *ac, const char *airline);

#define OBSLOG_PATH     "/assets/obslog.tsv"
#define OBSLOG_OLD_PATH "/assets/obslog.old.tsv"
