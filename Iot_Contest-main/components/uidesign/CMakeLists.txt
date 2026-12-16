file(GLOB_RECURSE UIDESIGN_C_SRCS
                    custom/*.c
                    main_design/*.c
                    main_design/events/handle_screen/*.c
                    main_design/events/setting_screen/*.c
                    main_design/guider_fonts/*.c
                    main_design/images/*.c
                    wifi/*.c
                    sntp_sync/*.c
                    progress_indicator/*.c
                    confirm_dialog/*.c
                    toast/*.c
                    real_time_data/*.c
                    usb_host_csi/*.c
                    usb_host_csi/posture/*.c
                    usb_host_csi/posture/uploader/*.c
                    warning_button/*.c
                    alarm_buzzer/*.c
                    fall_detection_alarm/*.c
                    )

# file(GLOB_RECURSE UIDESIGN_CXX_SRCS
#                     camera_display/camera_display.cpp
#                     )

# if(CONFIG_ENABLE_INSULATOR_DETECT)
#     list(APPEND UIDESIGN_CXX_SRCS camera_display/insulator_detect/camera_insulator_detect.cpp)
# endif()

set(UIDESIGN_DIR
    custom
    main_design
    main_design/events/handle_screen
    main_design/events/setting_screen
    main_design/guider_customer_fonts
    main_design/guider_fonts
    main_design/images
    wifi
    sntp_sync
    progress_indicator
    confirm_dialog
    toast
    real_time_data
    usb_host_csi
    usb_host_csi/posture
    usb_host_csi/posture/uploader
    warning_button
    alarm_buzzer
    fall_detection_alarm
    )

# if(CONFIG_ENABLE_INSULATOR_DETECT)
#     list(APPEND UIDESIGN_DIR camera_display/insulator_detect)
# endif()

set(UIDESIGN_REQUIRES lvgl__lvgl esp_event esp_wifi nvs_flash mqtt json esp_http_client esp_mm csi_posture_detect usb_host_cdc_acm espressif__esp32_p4_function_ev_board_noglib esp_lcd espressif__esp_lvgl_adapter espressif__esp_codec_dev)


idf_component_register(
    SRCS ${UIDESIGN_C_SRCS} ${UIDESIGN_CXX_SRCS}
    INCLUDE_DIRS ${UIDESIGN_DIR}
    REQUIRES ${UIDESIGN_REQUIRES})

target_compile_options(
    ${COMPONENT_LIB}
    PRIVATE
    $<$<COMPILE_LANGUAGE:C>:
        -Wno-format
        -Wno-incompatible-pointer-types
        -Wno-int-conversion
    >
    $<$<COMPILE_LANGUAGE:CXX>:
        -Wno-format
        -Wno-conversion-null
        -Wno-attributes
        -Wno-write-strings
    >
    -DLV_LVGL_H_INCLUDE_SIMPLE
)
