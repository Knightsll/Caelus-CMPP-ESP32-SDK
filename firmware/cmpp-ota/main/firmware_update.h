#pragma once
#include "cmpp/cmpp.h"
#include "esp_err.h"

esp_err_t firmware_update_boot(void);
esp_err_t firmware_update_register(cmpp_runtime_t *runtime);
esp_err_t firmware_update_confirm(void);
