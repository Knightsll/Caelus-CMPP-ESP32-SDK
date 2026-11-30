set(shared "${CMAKE_CURRENT_LIST_DIR}/../../../main")
idf_component_register(
    SRCS "ota_main.c" "firmware_update.c" "${shared}/cmpp_device_server.c"
         "${shared}/device_identity.c" "${shared}/network.c"
    INCLUDE_DIRS "." "${shared}"
    EMBED_FILES "${shared}/portal.html"
    PRIV_REQUIRES app_update esp_http_client esp_http_server esp_event esp_timer
        esp_wifi esp_netif esp_app_format mbedtls lwip nvs_flash mdns cjson
        network_provisioning dns_server mcp-c-sdk caelus_cmpp_adapter_mcp
        caelus_cmpp_platform_esp32)
