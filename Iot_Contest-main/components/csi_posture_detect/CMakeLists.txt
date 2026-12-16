set(src_dirs     .)
set(include_dirs include)
set(requires     esp-dl)

set(packed_model ${BUILD_DIR}/espdl_models/csi_posture.espdl)

idf_component_register(
    SRCS csi_posture_detect.cpp
    INCLUDE_DIRS ${include_dirs}
    REQUIRES ${requires}
)

# ---- model packing ----
# 与 digit_recognizer 完全一致的流程: pack_model.py 把 .espdl 包成 PDL1 头 + 数据的镜像,
# 之后由 cmake/utilities.cmake 中的 target_add_aligned_binary_data() 把二进制嵌入
# app bin,链接时通过 _binary_csi_posture_espdl_start 符号引用。
include(${COMPONENT_DIR}/cmake/utilities.cmake)

if (NOT CONFIG_CSI_POSTURE_DETECT_MODEL_IN_SDCARD)
    if (IDF_TARGET STREQUAL "esp32p4")
        set(models_dir ${COMPONENT_DIR}/models/p4)
    else()
        message(FATAL_ERROR "csi_posture_detect currently provides models only for esp32p4.")
    endif()

    file(MAKE_DIRECTORY ${BUILD_DIR}/espdl_models)
    set(models ${models_dir}/csi_posture.espdl)

    set(pack_model_exe ${COMPONENT_DIR}/pack_model.py)
    add_custom_command(
        OUTPUT ${packed_model}
        COMMENT "Prepare CSI posture detection model..."
        COMMAND python ${pack_model_exe} --model_path ${models} --out_file ${packed_model}
        DEPENDS ${models}
        VERBATIM)

    if(CONFIG_CSI_POSTURE_DETECT_MODEL_IN_FLASH_RODATA)
        target_add_aligned_binary_data(${COMPONENT_LIB} ${packed_model} BINARY)
    endif()

    if(CONFIG_CSI_POSTURE_DETECT_MODEL_IN_FLASH_PARTITION)
        add_custom_target(csi_posture_model ALL DEPENDS ${packed_model})
        add_dependencies(flash csi_posture_model)
        esptool_py_flash_to_partition(flash "csi_posture" ${packed_model})
    endif()
endif()
