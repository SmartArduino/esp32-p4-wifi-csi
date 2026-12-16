file(GLOB_RECURSE srcs
    lvgl_adapter_init.c
    main.cpp
)

set(include_dirs
    .
)

# === csi_test 例程源文件(无屏幕显示, 串口输出) ===
# 通过编译 main/csi_test/main.cpp 替换原 main.cpp。
# 原 main.cpp(含 LVGL 屏显)保持注释, 切换时改 srcs 即可。
#
# 数据流:
#   S3 (USB CDC) --> usb_host_sc_bridge_init()
#                       --> csi_posture_integration_init() (加载 4 类 .espdl)
#                       --> parser_task: csi_push_decode + csi_dedup
#                       --> csi_posture_integration_submit() (4 板对齐 + 推理)
#                       --> printf("[POSTURE] ...")  → 默认 UART
# file(GLOB_RECURSE csi_test_srcs
#     csi_test/main.cpp
#     csi_test/usb_host_csi/csi_dedup.c
#     csi_test/usb_host_csi/csi_dup_monitor.c
#     csi_test/usb_host_csi/csi_event_queue.c
#     csi_test/usb_host_csi/csi_push_decode.c
#     csi_test/usb_host_csi/ring_buffer.c
#     csi_test/usb_host_csi/sc_protocol.c
#     csi_test/usb_host_csi/usb_host_sc_bridge.c
#     csi_test/usb_host_csi/posture/csi_posture_integration.c
# )

# # 注: csi_test/usb_host_csi/posture/uploader/ 故意不加入:
# #   - uploader 依赖 screen_data.h / wifi_manager.h / esp_http_client,
# #     与"无屏幕 + 仅串口"的最小例程目标冲突;
# #   - 需要联网 POST 时再单独启用并补 REQUIRES(json / esp_http_client / wifi_manager ...)。

# set(csi_test_include_dirs
#     csi_test/usb_host_csi
#     csi_test/usb_host_csi/posture
# )

# set(csi_test_requires
#     csi_posture_detect
#     usb_host_cdc_acm
#     espressif__esp32_p4_function_ev_board_noglib
#     nvs_flash
# )

idf_component_register(
    SRCS ${srcs}
    INCLUDE_DIRS ${include_dirs}
)
# idf_component_register(
#     SRCS ${csi_test_srcs}
#     INCLUDE_DIRS ${include_dirs} ${csi_test_include_dirs}
#     REQUIRES ${csi_test_requires}
# )

idf_component_get_property(LVGL_LIB lvgl__lvgl COMPONENT_LIB)
target_compile_options(
    ${LVGL_LIB}
    PRIVATE
        -DLV_LVGL_H_INCLUDE_SIMPLE
)

if(CONFIG_LV_MEM_CUSTOM)
    target_compile_options(
        ${LVGL_LIB}
        PRIVATE
            "-DLV_MEM_CUSTOM_ALLOC(x)=heap_caps_malloc(x, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)"
    )
endif()

if(IS_DIRECTORY "${PROJECT_DIR}/spiffs")
    spiffs_create_partition_image(storage "${PROJECT_DIR}/spiffs" FLASH_IN_PROJECT)
endif()
