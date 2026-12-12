#pragma once

#include "driver/i2c_master.h"

esp_err_t p4_86_audio_init(i2c_master_bus_handle_t bus);
void p4_86_audio_notify(void);
