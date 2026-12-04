idf_component_register(
    SRCS "orb_ota.c"
    INCLUDE_DIRS "."
    REQUIRES
        ui
        orb_net
        app_update
        esp_app_format
        esp_partition
        esp_http_client
        esp_system
        mbedtls
        json
        fatfs
        vfs
)
