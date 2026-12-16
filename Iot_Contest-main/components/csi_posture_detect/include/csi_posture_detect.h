#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 单个接收板的 CSI 原始帧(1 个时间点)— 双通道(幅值+相位)。
 *
 * 字段与 S3-BaseBoard 输出 CSV 的二进制等价描述保持一致:
 *   - slot_id    : 0~3
 *   - amp_data   : 57 个 int8 幅值,= sqrt(imag²+real²),DC=0,
 *                  先 clip[0,200] 再 ×(127/200) 量化到 int8 正半轴 clip[0,127]。
 *                  127/200 ≈ 0.635 是幅值量化比例因子(类比相位的 ×40)。
 *                  detect 层归一化时会先 ×(200/127) 还原回 [0,200] 训练分布再做 Z-score,
 *                  与训练侧 preprocess.py _safe_amplitude(clip[0,200]) 严格对齐。
 *   - phase_data : 57 个 int8 相位,= sanitize_phase(atan2(imag,real)) × 40,
 *                  DC=0,clip[-127,127]。40 ≈ 127/π 用于填充 int8 范围,
 *                  detect 层归一化时会还原 / 40 再做 Z-score。
 *
 * 双通道布局与训练侧 preprocess.py extract_features 严格一致:
 *   channels [0:4] = 幅值,channels [4:8] = 相位
 */
typedef struct {
    uint8_t slot_id;
    const int8_t *amp_data;    ///< 57 个 int8 幅值(amp×(127/200), clip[0,127])
    const int8_t *phase_data;  ///< 57 个 int8 相位(sanitize_phase×40, clip[-127,127])
} csi_posture_board_frame_t;

/**
 * @brief 4 板合成的滑动窗口输入(1 帧推理样本)。
 */
typedef struct {
    csi_posture_board_frame_t boards[4];
    int64_t timestamp_us;
} csi_posture_window_t;

/// 4 分类标签总数(必须与训练侧 stats.json 的 class_to_id 一致)。
#define CSI_POSTURE_NUM_CLASSES 4

/// 标签名, 与训练侧顺序严格一致: empty / falling / sitting / walking。
extern const char *csi_posture_label_names[CSI_POSTURE_NUM_CLASSES];

/**
 * @brief 推理结果。
 */
typedef struct {
    int label;                       ///< 0=empty, 1=falling, 2=sitting, 3=walking
    float score;                     ///< softmax 概率(0~1)
    const char *label_name;          ///< 可读标签字符串
    float probs[CSI_POSTURE_NUM_CLASSES]; ///< 4 类完整概率, 顺序与 label_names 一致
} csi_posture_result_t;

/**
 * @brief 初始化姿态识别组件(加载 .espdl 模型,分配窗口缓存)。
 *
 * 多次调用幂等,内部仅第一次执行实际加载。
 *
 * @return
 *      - ESP_OK: 成功
 *      - ESP_ERR_INVALID_STATE: 组件已初始化
 *      - ESP_ERR_NO_MEM: 内存分配失败
 *      - ESP_FAIL: 模型加载失败或输入/输出维度不匹配
 */
esp_err_t csi_posture_detect_init(void);

/**
 * @brief 释放姿态识别组件。
 */
void csi_posture_detect_deinit(void);

/**
 * @brief 判断组件是否就绪(模型+窗口缓存都已就绪)。
 */
bool csi_posture_detect_is_ready(void);

/**
 * @brief 设置模型所在目标平台(影响 ESP-DL 后端选择)。
 *
 * 默认是 ESP32-P4。训练侧已量化,目标是 int8。
 */
void csi_posture_detect_set_target(const char *target_name);

/**
 * @brief 覆盖 Z-score 归一化参数(默认值 = (0, 1) 即 identity)。
 *
 * 训练侧 stats.json 里保存了 per-subcarrier 的 mean / std;若调用方
 * 想用更精细的归一化,可通过本接口注入。需要 std > 0 且 <= 1000。
 */
esp_err_t csi_posture_detect_set_normalize(float mean, float std);

/**
 * @brief 喂入 1 个新的 CSI 原始帧(来自 1 个接收板)。
 *
 * 组件内部会维护一个长度为 @ref csi_posture_detect_set_window_size 的
 * 时间窗口;每收到 1 帧,所有 4 个板的数据被攒齐后才触发 1 次推理
 * (基于 slot 集合的 mask, 同一 slot 短时间内重复递交不会算作新的 slot)。
 *
 * @param[in] board 板级帧(只读,内部按值拷贝)
 *
 * @return
 *      - ESP_OK: 帧已缓存
 *      - ESP_ERR_INVALID_STATE: 未初始化或组件异常
 *      - ESP_ERR_INVALID_ARG: 字段非法(例如 amp_data==NULL)
 */
esp_err_t csi_posture_detect_push_frame(const csi_posture_board_frame_t *board);

/**
 * @brief 重置内部时间窗口(例如场景切换时调用)。
 */
void csi_posture_detect_reset(void);

/**
 * @brief 设置推理窗口大小(滑动窗口长度,单位:采样帧数)。
 *
 * 必须在 @ref csi_posture_detect_init 之前调用。默认 20。
 */
esp_err_t csi_posture_detect_set_window_size(int size);

/**
 * @brief 查询最近一次推理结果(若尚未触发任何推理,返回 false)。
 */
bool csi_posture_detect_get_last_result(csi_posture_result_t *out_result);

/**
 * @brief 查询最近一次推理耗时(微秒)。
 *
 * 包含 normalize_and_quantize_input + model->run 的总耗时,
 * 不含 push_frame 的窗口管理开销。供上层打印 cost 字段。
 * 未触发过推理时返回 0。
 */
int64_t csi_posture_detect_get_last_infer_cost_us(void);

/**
 * @brief 直接对一段外部窗口(已对齐的 8×57×T 双通道)执行一次推理。
 *
 * 主要用于 P4 主机从 S3 拉满一个完整窗口后批量送入,避免使用
 * push_frame 状态机。常用于调试 / 离线回灌。
 *
 * @param data         int8 缓冲,布局 [8][T][57](channel-major,与训练 .npy 一致)
 *                     channels [0:4]=幅值(amp×(127/200), clip[0,127]),
 *                     [4:8]=相位(sanitize_phase×40, -127..127)
 *                     注意:幅值必须按 127/200 比例预量化,detect 层归一化前会
 *                     ×(200/127) 还原回 [0,200] 训练分布。直接灌入 clip[0,127]
 *                     的原始幅值会导致分布偏移、推理结果偏向 walking。
 * @param channels     必须为 8
 * @param subcarriers  必须为 57
 * @param frames       必须等于 window_size
 */
esp_err_t csi_posture_detect_run_window(const int8_t *data,
                                        int channels,
                                        int subcarriers,
                                        int frames,
                                        csi_posture_result_t *out_result);

#ifdef __cplusplus
}
#endif
