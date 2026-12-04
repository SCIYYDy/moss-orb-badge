set(ORB_WEB_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../..")
set(ORB_WEB_INDEX_HTML "${ORB_WEB_ROOT}/web/index.html")
set(ORB_WEB_NOTES_HTML "${ORB_WEB_ROOT}/web/notes.html")
set(ORB_WEB_SETUP_HTML "${ORB_WEB_ROOT}/web/setup.html")
set(ORB_WEB_ASSETS_C "${CMAKE_CURRENT_BINARY_DIR}/orb_web_assets.c")

idf_component_register(
    SRCS
        "orb_web.c"
        "${ORB_WEB_ASSETS_C}"
    INCLUDE_DIRS "include"
    REQUIRES
        ui
        orb_net
        orb_ota
        esp_http_server
        esp_system
        json
        lwip
        fatfs
        vfs
)

if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    add_custom_command(
        OUTPUT "${ORB_WEB_ASSETS_C}"
        COMMAND python3 "${CMAKE_CURRENT_LIST_DIR}/pack_assets.py"
                "${ORB_WEB_INDEX_HTML}"
                "${ORB_WEB_NOTES_HTML}"
                "${ORB_WEB_SETUP_HTML}"
                "${ORB_WEB_ASSETS_C}"
        DEPENDS "${CMAKE_CURRENT_LIST_DIR}/pack_assets.py"
                "${ORB_WEB_INDEX_HTML}"
                "${ORB_WEB_NOTES_HTML}"
                "${ORB_WEB_SETUP_HTML}"
        COMMENT "Compressing web assets for orb_web"
        VERBATIM
    )
endif()
