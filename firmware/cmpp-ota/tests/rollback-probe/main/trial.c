/* Hardware test fixture. Reset an unconfirmed trial to exercise the bootloader. */
#include "esp_ota_ops.h"
#include "esp_system.h"

void app_main(void)
{
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
        state == ESP_OTA_IMG_PENDING_VERIFY) {
        esp_restart();
    }
}
