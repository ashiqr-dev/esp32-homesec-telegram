#pragma once
#include "esp_err.h"

esp_err_t telegram_init(void);
esp_err_t telegram_getme(void);
esp_err_t telegram_getupdates(void);
