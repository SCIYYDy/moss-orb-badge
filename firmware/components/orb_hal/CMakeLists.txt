idf_component_register(
    SRCS
        "orb_hal_display.c"
        "orb_hal_imu.c"
        "orb_hal_power.c"
        "orb_hal_buttons.c"
        "orb_hal_audio.c"
        "orb_hal_platform.c"
        "orb_hal_fs.c"
    INCLUDE_DIRS "include"
    REQUIRES
        ui
        waveshare__esp32_s3_touch_amoled_1_75c
        waveshare__qmi8658
        driver
        esp_timer
        esp_pm
        esp_wifi
        esp_lcd
        nvs_flash
        fatfs
        wear_levelling
        espressif__esp-sr
    PRIV_REQUIRES
        espressif__esp_lcd_co5300
    LDFRAGMENTS
        "linker.lf"
)

# Ensure orb_hal_fs.c.obj is linked before ui/libui.a resolves orb_platform_fs_*
target_link_libraries(${COMPONENT_LIB} INTERFACE "-u orb_platform_fs_init")
