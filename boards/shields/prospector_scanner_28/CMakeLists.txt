if(CONFIG_SHIELD_PROSPECTOR_SCANNER_28)
    set(SCANNER_SRC_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../prospector_scanner/src)

    target_sources(app PRIVATE ${SCANNER_SRC_DIR}/backlight_init.c)
    target_sources(app PRIVATE ${SCANNER_SRC_DIR}/fault_recovery.c)

    target_sources_ifdef(CONFIG_ZMK_DISPLAY_STATUS_SCREEN_CUSTOM app PRIVATE ${SCANNER_SRC_DIR}/custom_status_screen.c)
    target_sources_ifdef(CONFIG_ZMK_DISPLAY_STATUS_SCREEN_CUSTOM app PRIVATE ${SCANNER_SRC_DIR}/hello_widget.c)
    target_sources_ifdef(CONFIG_ZMK_DISPLAY_STATUS_SCREEN_CUSTOM app PRIVATE ${SCANNER_SRC_DIR}/events/swipe_gesture_event.c)
    target_sources_ifdef(CONFIG_PROSPECTOR_TOUCH_ENABLED app PRIVATE ${SCANNER_SRC_DIR}/touch_handler.c)
    target_sources_ifdef(CONFIG_ZMK_DISPLAY_STATUS_SCREEN_CUSTOM app PRIVATE ${SCANNER_SRC_DIR}/display_settings.c)
    target_sources_ifdef(CONFIG_ZMK_DISPLAY_STATUS_SCREEN_CUSTOM app PRIVATE ${SCANNER_SRC_DIR}/brightness_control.c)
    target_sources_ifdef(CONFIG_ZMK_DISPLAY_STATUS_SCREEN_CUSTOM app PRIVATE ${SCANNER_SRC_DIR}/system_settings_widget.c)
    target_sources_ifdef(CONFIG_ZMK_DISPLAY_STATUS_SCREEN_CUSTOM app PRIVATE ${SCANNER_SRC_DIR}/fonts/NerdFonts_Regular_40.c)
    target_sources_ifdef(CONFIG_ZMK_DISPLAY_STATUS_SCREEN_CUSTOM app PRIVATE ${SCANNER_SRC_DIR}/prospector_layouts.c)
    target_sources_ifdef(CONFIG_ZMK_DISPLAY_STATUS_SCREEN_CUSTOM app PRIVATE ${SCANNER_SRC_DIR}/field_layout.c)
    target_sources_ifdef(CONFIG_ZMK_DISPLAY_STATUS_SCREEN_CUSTOM app PRIVATE ${SCANNER_SRC_DIR}/operator_layout.c)
    target_sources_ifdef(CONFIG_ZMK_DISPLAY_STATUS_SCREEN_CUSTOM app PRIVATE ${SCANNER_SRC_DIR}/radii_layout.c)

    target_sources_ifdef(CONFIG_ZMK_DISPLAY_STATUS_SCREEN_CUSTOM app PRIVATE
        ${SCANNER_SRC_DIR}/fonts_carrefinho/DINish_Condensed_Semibold_20.c
        ${SCANNER_SRC_DIR}/fonts_carrefinho/DINish_Condensed_Semibold_22.c
        ${SCANNER_SRC_DIR}/fonts_carrefinho/DINish_Expanded_Light_36.c
        ${SCANNER_SRC_DIR}/fonts_carrefinho/DINish_Medium_24.c
        ${SCANNER_SRC_DIR}/fonts_carrefinho/FG_Medium_20.c
        ${SCANNER_SRC_DIR}/fonts_carrefinho/FG_Medium_21.c
        ${SCANNER_SRC_DIR}/fonts_carrefinho/FG_Medium_24.c
        ${SCANNER_SRC_DIR}/fonts_carrefinho/FG_Medium_26.c
        ${SCANNER_SRC_DIR}/fonts_carrefinho/FR_Medium_32.c
        ${SCANNER_SRC_DIR}/fonts_carrefinho/FR_Regular_30.c
        ${SCANNER_SRC_DIR}/fonts_carrefinho/FR_Regular_36.c
        ${SCANNER_SRC_DIR}/fonts_carrefinho/FR_Regular_48.c
        ${SCANNER_SRC_DIR}/fonts_carrefinho/FR_Thin_48.c
        ${SCANNER_SRC_DIR}/fonts_carrefinho/PPF_NarrowThin_64.c
        ${SCANNER_SRC_DIR}/fonts_carrefinho/Symbols_Bold_26.c
        ${SCANNER_SRC_DIR}/fonts_carrefinho/Symbols_Medium_28.c
        ${SCANNER_SRC_DIR}/fonts_carrefinho/Symbols_Regular_28.c
        ${SCANNER_SRC_DIR}/fonts_carrefinho/Symbols_Semibold_28.c
        ${SCANNER_SRC_DIR}/fonts_carrefinho/Symbols_Semibold_32.c
    )

    target_include_directories(app PRIVATE ${SCANNER_SRC_DIR})
endif()
