idf_component_register(
    SRCS
        "orb_hal_display.c"
        "orb_hal_imu.c"
        "orb_hal_power.c"
        "orb_hal_buttons.c"
        "orb_hal_audio.c"
        "orb_hal_platform.c"
    INCLUDE_DIRS "include"
    REQUIRES
        ui
        waveshare__esp32_s3_touch_amoled_1_75c
        waveshare__qmi8658
        driver
        esp_timer
        nvs_flash
)
