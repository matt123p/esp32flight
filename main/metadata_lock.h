#pragma once

#include "lvgl_port.h"

/* Enrichment has one writer. UI readers already hold this recursive lock.
 * Publish only finished records, never hold the lock across HTTP or flash. */
static inline void metadata_lock(void)
{
    lvgl_port_lock(-1);
}

static inline void metadata_unlock(void)
{
    lvgl_port_unlock();
}
