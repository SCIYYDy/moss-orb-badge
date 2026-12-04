idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "."
    REQUIRES orb_hal orb_web ui nvs_flash orb_net svc esp_partition orb_ota
)

# Pack LVGL binary fonts (assets/fonts/*.bin) into ORBA v1 image for the 'assets' partition
# and register it with `idf.py flash` via esptool_py_flash_to_partition.
if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    set(ORB_REPO_ROOT "${CMAKE_CURRENT_LIST_DIR}/../..")
    set(ORB_FONTS_DIR "${ORB_REPO_ROOT}/assets/fonts")
    set(ORB_PACK_SCRIPT "${ORB_REPO_ROOT}/tools/fonts/pack_assets.py")
    set(ORB_PARTITIONS_CSV "${CMAKE_CURRENT_LIST_DIR}/../partitions.csv")
    set(ORB_ASSETS_BIN "${CMAKE_BINARY_DIR}/assets.bin")
    set(ORB_FONT_BINS
        "${ORB_FONTS_DIR}/orb_font_ui_20.bin"
        "${ORB_FONTS_DIR}/orb_font_ui_26.bin"
        "${ORB_FONTS_DIR}/orb_font_ui_36.bin"
        "${ORB_FONTS_DIR}/orb_font_display_76.bin"
    )

    idf_build_get_property(python_exe PYTHON)
    add_custom_command(
        OUTPUT "${ORB_ASSETS_BIN}"
        COMMAND "${python_exe}" "${ORB_PACK_SCRIPT}"
                --in-dir "${ORB_FONTS_DIR}"
                --out "${ORB_ASSETS_BIN}"
                --partitions-csv "${ORB_PARTITIONS_CSV}"
                --partition-label assets
        DEPENDS "${ORB_PACK_SCRIPT}" "${ORB_PARTITIONS_CSV}" ${ORB_FONT_BINS}
        COMMENT "Packing binary font assets into ${ORB_ASSETS_BIN}"
        VERBATIM
    )
    add_custom_target(orb_assets_bin ALL DEPENDS "${ORB_ASSETS_BIN}")
    esptool_py_flash_to_partition(flash "assets" "${ORB_ASSETS_BIN}")
    add_dependencies(flash orb_assets_bin)
endif()
