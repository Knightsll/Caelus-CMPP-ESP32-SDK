/* SPDX-License-Identifier: Apache-2.0 */
#include "board_profile.h"
#include "cmpp/cmpp_platform_esp32.h"
#include "cmpp_device_server.h"
#include "device_identity.h"
#include "firmware_update.h"
#include "network.h"
#include "nvs_flash.h"
#include "esp_wifi.h"

#if !CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE || !CONFIG_MCP_HTTP_AUTH_ENABLE || CONFIG_CMPP_BOARD_MQTT_ENABLE
#error "The OTA test device requires boot rollback and the authenticated MCP transport"
#endif

void app_main(void)
{
    ESP_ERROR_CHECK(firmware_update_boot());
    ESP_ERROR_CHECK(nvs_flash_init());
    device_identity_t identity;
    ESP_ERROR_CHECK(device_identity_load(&identity));
    cmpp_esp32_platform_t *platform;
    ESP_ERROR_CHECK(cmpp_esp32_platform_create(NULL, &platform) == CMPP_OK ? ESP_OK : ESP_FAIL);
    const cmpp_runtime_config_t config = {
        .device_id = identity.device_uid, .profile_id = BOARD_PROFILE_ID,
        .max_capabilities = 1, .idempotency_cache_size = 8,
        .max_ttl_ms = 60000, .persist_state_version = true,
    };
    cmpp_runtime_t *runtime;
    ESP_ERROR_CHECK(cmpp_runtime_create(cmpp_esp32_platform_ops(platform), &config, &runtime) == CMPP_OK
                    ? ESP_OK : ESP_FAIL);
    ESP_ERROR_CHECK(firmware_update_register(runtime));
    ESP_ERROR_CHECK(network_connect());
    /* Match the 13 dBm limit used by the original C3 lamp firmware. */
    ESP_ERROR_CHECK(esp_wifi_set_max_tx_power(52));
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    ESP_ERROR_CHECK(device_identity_load(&identity));
    ESP_ERROR_CHECK(cmpp_device_server_start(&identity, runtime));
    ESP_ERROR_CHECK(firmware_update_confirm());
}
