set(ORB_UI_SRCS
    "orb_theme.c"
    "orb_feedback.c"
    "orb_volume.c"
    "orb_res.c"
    "orb_orb_art.c"
    "orb_launcher.c"
    "orb_imu_cal.c"
    "orb_imu_filter.c"
    "orb_app.c"
    "apps/orb_apps.c"
    "apps/orb_app_moss.c"
    "apps/moss/orb_moss_face.c"
    "apps/moss/orb_moss_fake.c"
    "apps/orb_app_frame.c"
    "apps/orb_app_hourglass.c"
    "apps/hourglass/hg_sand.c"
    "apps/orb_app_snake.c"
    "apps/snake/snake_engine.c"
    "apps/orb_app_meeting.c"
    "apps/meeting/orb_meeting_fake.c"
    "media/orb_media.c"
    "apps/frame/orb_frame_jpeg.c"
    "apps/frame/orb_frame_player.c"
    "apps/frame/orb_frame_ribbon.c"
    "apps/frame/orb_frame_fake.c"
    "sys/orb_sys_prov.c"
    "apps/orb_live_async.c"
    "apps/moss/orb_moss_live.c"
    "apps/meeting/orb_meeting_live.c"
    "apps/frame/orb_frame_live.c"
    "fonts/orb_fonts.c"
    "apps/moss/orb_moss_emotion_rules.c"
    "orb_power.c"
    "sys/orb_sys_setup.c"
    "apps/orb_app_settings.c"
    "apps/moss/orb_moss_subtitle.c"
    "apps/moss/orb_moss_align.c"
    "apps/moss/orb_moss_ticker.c"
)

if(ESP_PLATFORM)
    idf_component_register(
        SRCS ${ORB_UI_SRCS}
        INCLUDE_DIRS "."
        REQUIRES lvgl
        PRIV_REQUIRES svc orb_net orb_ota espressif__dl_fft esp_pm
    )
    set_property(TARGET ${COMPONENT_LIB} PROPERTY LINK_INTERFACE_MULTIPLICITY 4)
else()
    add_library(orb_ui STATIC ${ORB_UI_SRCS})
    target_include_directories(orb_ui PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
    target_include_directories(orb_ui PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../svc")
    target_link_libraries(orb_ui PUBLIC lvgl)
endif()
