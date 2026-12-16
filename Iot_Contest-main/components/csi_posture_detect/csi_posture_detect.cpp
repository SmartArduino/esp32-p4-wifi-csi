#include "csi_posture_detect.h"

#include <inttypes.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "dl_define.hpp"
#include "dl_math.hpp"
#include "dl_model_base.hpp"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "csi_posture_normalize_data.h"

namespace {

static const char *TAG = "csi_posture_detect";

/// 模型期望的输入尺寸:channels × subcarriers × frames。
/// 双通道模型:8 通道 = 4 幅值板 + 4 相位板 × 57 子载波 × window_size。
static constexpr int kReceivers    = 4;   // 接收板数(slot 0..3)
static constexpr int kChannels     = 8;   // 4 amp + 4 phase, 与训练 in_channels 对齐
static constexpr int kSubcarriers  = 57;
static constexpr int kDefaultWin   = CONFIG_CSI_POSTURE_DETECT_INFERENCE_WINDOW;
/// 滑动步长(时间帧), 1 = 每个窗口满 1 次推理; 越大越省算力但延迟越高。
static constexpr int kStride       = CONFIG_CSI_POSTURE_DETECT_INFERENCE_STRIDE;
/// 4 板对齐超时, 单位 ms, 超过后允许窗口继续推进。
static constexpr int kSlotTimeoutUs = CONFIG_CSI_POSTURE_DETECT_SLOT_TIMEOUT_MS * 1000;

/// 相位 int8 量化比例因子:int8_phase = phase × kPhaseScale (clip[-127,127])
/// detect 层归一化前会还原 phase = int8_phase / kPhaseScale
/// 40 ≈ 127/π, 使 atan2 输出 [-π, π] 充分填充 int8 范围
static constexpr float kPhaseScale = 40.0f;
static constexpr float kPhaseInvScale = 1.0f / kPhaseScale;

/// 幅值 int8 量化比例因子(与 csi_posture_integration.c CSI_AMP_SCALE 严格一致):
///   int8_amp = amp_float × kAmpScale, clip[0, 127]
///   amp_float = int8_amp / kAmpScale  (detect 层归一化前还原)
/// 选 127/200 是为了让训练侧 [0, 200] 的幅值分布恰好填满 int8 的 [0, 127] 正半轴,
/// 与训练侧 preprocess.py _safe_amplitude(clip[0,200]) + amp_mean/amp_std 严格对齐。
/// 若不还原直接当 float 做 Z-score, amp 通道会从 [0,200] 被压缩到 [0,127],
/// 与训练统计量错配, 模型推理严重偏向 walking 类别。
static constexpr float kAmpScale     = 127.0f / 200.0f;   // ≈ 0.635f
static constexpr float kAmpInvScale  = 200.0f / 127.0f;   // ≈ 1.575f

/// 4 分类:empty / falling / sitting / walking,
/// 顺序与训练侧 stats.json 的 class_to_id 严格一致(wallking→walking 已修正)。
static constexpr int kNumClasses = CSI_POSTURE_NUM_CLASSES;

/// 4 类标签名, 通过 extern "C" 导出供其他组件使用。
/// 注意:不能放进匿名 namespace, 否则失去外部链接性。
/// 用 extern "C" 块包裹定义避免 'initialized and declared extern' 警告。
/// 内部代码直接使用 csi_posture_label_names, 不再维护重复的 kLabelNames。
extern "C" {
const char *csi_posture_label_names[kNumClasses] = {
    "empty", "falling", "sitting", "walking"
};
}

/// 训练时记录的 Z-score 归一化统计量(由训练侧导出)。
/// 57 个子载波(HT20)对应的 per-subcarrier 标量, 详细数值见
/// csi_posture_normalize_data.h。检测时按子载波应用 (x-mean)/std。
/// 使用 per-subcarrier 归一化而非单一全局常量是因为各子载波幅值分布差异巨大
/// (mean 0~28, std 6~11), 压扁会让模型无法区分信号/无声状态, 退化为单一类别预测。
static constexpr int kUsePerSubcarrierNorm =
    CONFIG_CSI_POSTURE_DETECT_USE_PER_SUBCARRIER_NORM;

/// 置信度阈值,低于该值时 label 仍给出但 score 标记为 <threshold。
static constexpr float kMinScore = (float)CONFIG_CSI_POSTURE_DETECT_MIN_SCORE / 100.0f;

#if CONFIG_CSI_POSTURE_DETECT_MODEL_IN_FLASH_RODATA
extern const uint8_t csi_posture_espdl[] asm("_binary_csi_posture_espdl_start");
static const char *s_model_path = reinterpret_cast<const char *>(csi_posture_espdl);
#elif CONFIG_CSI_POSTURE_DETECT_MODEL_IN_FLASH_PARTITION
static const char *s_model_path = "csi_posture";
#endif

struct detector_state_t {
    dl::Model *model;
    dl::TensorBase *input_tensor;
    dl::TensorBase *output_tensor;

    // 8 通道(4 amp + 4 phase)× 57 子载波 × window_size 的循环缓冲(int8)。
    int8_t *window_buf;
    int    window_size;
    int    frame_cursor;          // 当前已写入帧数(0..window_size-1)
    int64_t last_frame_us;

    // 板级时间戳对齐:每个 slot 的最近一次有效时间戳。
    int64_t board_last_us[4];

    // 最近一次推理结果。
    csi_posture_result_t last;
    // 最近一次推理耗时(us), 供 integration 层打印 cost 字段
    int64_t last_infer_cost_us;

    // 模型后端运行时,esp-dl 推荐使用单核模式(我们这里小模型足够)。
    dl::runtime_mode_t runtime;

    // 4 板齐一次:跟踪本窗口内已收到几个不同 slot 的最新一帧
    int8_t  slots_seen_mask;      // bit0..bit3 = slot 0..3 在本帧是否已到
    int8_t  last_seen_slot;      // 上一次落地的 slot, 用于去重
    int64_t mask_started_us;     // 当前 mask 周期起始时间, 用于超时判断

    // 归一化参数(可由调用方覆盖, 默认 = identity)
    float norm_mean;
    float norm_std;

    bool initialized;
};

static detector_state_t s_state = {};
static SemaphoreHandle_t s_mutex = nullptr;

static void lock(void)
{
    if (s_mutex) {
        xSemaphoreTakeRecursive(s_mutex, portMAX_DELAY);
    }
}

static void unlock(void)
{
    if (s_mutex) {
        xSemaphoreGiveRecursive(s_mutex);
    }
}

/// 把单个板的 amp + phase 两组 int8 数据拷贝到窗口槽位对应行。
///
/// window_buf 内存布局: [channel][frame][subcarrier] 平铺 (C-order)
///   - channels [0:4] = 幅值(对应 board 0..3)
///   - channels [4:8] = 相位(对应 board 0..3)
///   src_index = channel * (window_size * 57) + frame * 57 + subcarrier
static void write_board_slot(int8_t *dst_window,
                             int board,
                             const csi_posture_board_frame_t *frame)
{
    const int ws = s_state.window_size;
    // 幅值通道(channel = board, [0:4])
    int8_t *amp_row = dst_window + (board * kSubcarriers * ws)
                      + s_state.frame_cursor * kSubcarriers;
    if (frame->amp_data) {
        memcpy(amp_row, frame->amp_data, kSubcarriers * sizeof(int8_t));
    } else {
        memset(amp_row, 0, kSubcarriers * sizeof(int8_t));
    }
    // 相位通道(channel = board + 4, [4:8])
    int8_t *phase_row = dst_window + ((board + kReceivers) * kSubcarriers * ws)
                        + s_state.frame_cursor * kSubcarriers;
    if (frame->phase_data) {
        memcpy(phase_row, frame->phase_data, kSubcarriers * sizeof(int8_t));
    } else {
        memset(phase_row, 0, kSubcarriers * sizeof(int8_t));
    }
}

/// 把 int8 窗口按训练侧得到的 scale 反量化成 float,再 Z-score 归一化,
/// 之后用模型输入 scale 重新量化到 int8。
///
/// window_buf 内存布局: [channel][frame][subcarrier] 平铺 (C-order)
///   src_index = channel * (window_size * 57) + frame * 57 + subcarrier
///   channel ∈ [0,4):幅值(int8 = amp × (127/200), 需 × (200/127) 还原)
///   channel ∈ [4,8):相位(int8 = phase × 40, 需 / 40 还原为弧度)
///
/// 模型输入张量形状 [1, 57, 20, 8] (ESP-DL NHWC, ESP-PPQ 量化时从
/// 训练侧 ONNX [1, 8, 57, 20] 转换而来):
///   dst_index = subcarrier * (window_size * 8) + frame * 8 + channel
///
/// 双通道归一化(与训练 preprocess.normalize 一致):
///   - 幅值通道: (v / kAmpScale - amp_mean) / amp_std
///   - 相位通道: (v / kPhaseScale - phase_mean) / phase_std
///
/// 中值滤波(与训练 preprocess.smooth_amplitude 一致):
///   - 在归一化前对每个 (slot, subcarrier) 的时间序列做 3 点中值滤波
///   - 仅作用于幅值通道;相位通道不滤波,避免破坏相位连续性
static void normalize_and_quantize_input(void)
{
    int8_t *input_ptr = s_state.input_tensor->get_element_ptr<int8_t>();
    float inv_scale = 1.0f / DL_SCALE(s_state.input_tensor->get_exponent());
    const int8_t *src = s_state.window_buf;
    const int ws = s_state.window_size;

    // 预提取 4 个 slot × 57 个子载波的幅值时间序列, 反量化回 [0, 200] 并做 3 点中值滤波。
    // 与训练侧 preprocess.smooth_amplitude 严格一致:
    //   for slot in 4: arr_features[:, slot, :] = medfilt(arr_features[:, slot, :], kernel=3)
    // 边界处理:ws < 3 时不滤波;端点保留原值(与 scipy.signal.medfilt 'symmetric' 近似)。
    //
    // 缓存大小:4 板 × 57 子载波 × ws 帧, 默认 ws=20 → 4560 float ≈ 18KB;
    // Kconfig 上限 ws=200 → 45.6KB, 单次推理栈分配会爆, 故走 heap。
    // 频次低(每 stride 帧一次推理), 性能可接受。
    const int amp_filtered_len = kReceivers * kSubcarriers * ws;
    float *amp_filtered = static_cast<float *>(
        heap_caps_malloc(amp_filtered_len * sizeof(float),
                         MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (!amp_filtered) {
        // 兜底:不加滤波, 直接逐通道反量化+归一化写入 input_ptr。
        // 仅在内存极度紧张时发生, 不影响正确性, 只是幅值通道未滤波。
        for (int sc = 0; sc < kSubcarriers; ++sc) {
            for (int f = 0; f < ws; ++f) {
                for (int c = 0; c < kChannels; ++c) {
                    int src_idx = c * (ws * kSubcarriers) + f * kSubcarriers + sc;
                    int dst_idx = sc * (ws * kChannels) + f * kChannels + c;
                    float v = static_cast<float>(src[src_idx]);
                    if (c < kReceivers) {
                        v *= kAmpInvScale;       // amp 反量化
                    } else {
                        v *= kPhaseInvScale;     // phase 反量化
                    }
                    if (kUsePerSubcarrierNorm) {
                        float mean = (c < kReceivers) ? csi_posture_subcarrier_mean[sc]
                                                      : csi_posture_subcarrier_phase_mean[sc];
                        float sd   = (c < kReceivers) ? csi_posture_subcarrier_std[sc]
                                                      : csi_posture_subcarrier_phase_std[sc];
                        if (sd < 1e-6f) sd = 1.0f;
                        v = (v - mean) / sd;
                    } else {
                        v = (v - s_state.norm_mean) / s_state.norm_std;
                    }
                    input_ptr[dst_idx] = dl::quantize<int8_t>(v, inv_scale);
                }
            }
        }
        return;
    }

    // 第 1 步:反量化 + 拷贝到 amp_filtered
    for (int b = 0; b < kReceivers; ++b) {
        for (int f = 0; f < ws; ++f) {
            for (int sc = 0; sc < kSubcarriers; ++sc) {
                int src_idx = b * (ws * kSubcarriers) + f * kSubcarriers + sc;
                int dst = b * (ws * kSubcarriers) + f * kSubcarriers + sc;
                amp_filtered[dst] = static_cast<float>(src[src_idx]) * kAmpInvScale;
            }
        }
    }

    // 第 2 步:对每个 (b, sc) 的时间序列做 3 点中值滤波(原地)
    // 使用一个固定大小的栈缓冲承载单条时间序列(ws 上限 200, 256 足够)
    if (ws >= 3 && ws <= 256) {
        float buf[256];
        for (int b = 0; b < kReceivers; ++b) {
            for (int sc = 0; sc < kSubcarriers; ++sc) {
                int base = b * (ws * kSubcarriers) + sc;  // f=0 时的索引
                // 拷出时间序列 (stride = kSubcarriers)
                for (int f = 0; f < ws; ++f) {
                    buf[f] = amp_filtered[base + f * kSubcarriers];
                }
                // 中间点取 3 点中值, 端点保留原值
                for (int f = 1; f < ws - 1; ++f) {
                    float a  = buf[f - 1];
                    float c  = buf[f];
                    float b2 = buf[f + 1];
                    float mid;
                    if ((a <= c && c <= b2) || (b2 <= c && c <= a)) {
                        mid = c;
                    } else if ((c <= a && a <= b2) || (b2 <= a && a <= c)) {
                        mid = a;
                    } else {
                        mid = b2;
                    }
                    amp_filtered[base + f * kSubcarriers] = mid;
                }
            }
        }
    }

    // 第 3 步:Z-score 归一化 + 重新量化到 int8, 写入 input_ptr (NHWC)
    if (kUsePerSubcarrierNorm) {
        for (int sc = 0; sc < kSubcarriers; ++sc) {
            float amp_mean = csi_posture_subcarrier_mean[sc];
            float amp_std  = (csi_posture_subcarrier_std[sc] > 1e-6f)
                                ? csi_posture_subcarrier_std[sc]
                                : 1.0f;
            float ph_mean  = csi_posture_subcarrier_phase_mean[sc];
            float ph_std   = (csi_posture_subcarrier_phase_std[sc] > 1e-6f)
                                ? csi_posture_subcarrier_phase_std[sc]
                                : 1.0f;
            for (int f = 0; f < ws; ++f) {
                // 幅值通道 [0:4]:用滤波+反量化后的值
                for (int b = 0; b < kReceivers; ++b) {
                    int dst_idx = sc * (ws * kChannels) + f * kChannels + b;
                    float v = amp_filtered[b * (ws * kSubcarriers) + f * kSubcarriers + sc];
                    v = (v - amp_mean) / amp_std;
                    input_ptr[dst_idx] = dl::quantize<int8_t>(v, inv_scale);
                }
                // 相位通道 [4:8]:先 / kPhaseScale 还原弧度, 再 Z-score
                for (int b = 0; b < kReceivers; ++b) {
                    int src_idx = (b + kReceivers) * (ws * kSubcarriers)
                                  + f * kSubcarriers + sc;
                    int dst_idx = sc * (ws * kChannels) + f * kChannels + (b + kReceivers);
                    float v = static_cast<float>(src[src_idx]) * kPhaseInvScale;
                    v = (v - ph_mean) / ph_std;
                    input_ptr[dst_idx] = dl::quantize<int8_t>(v, inv_scale);
                }
            }
        }
    } else {
        // 全局归一化(回退路径, 调试用)
        for (int sc = 0; sc < kSubcarriers; ++sc) {
            for (int f = 0; f < ws; ++f) {
                // 幅值通道 [0:4]:用滤波+反量化后的值
                for (int b = 0; b < kReceivers; ++b) {
                    int dst_idx = sc * (ws * kChannels) + f * kChannels + b;
                    float v = amp_filtered[b * (ws * kSubcarriers) + f * kSubcarriers + sc];
                    v = (v - s_state.norm_mean) / s_state.norm_std;
                    input_ptr[dst_idx] = dl::quantize<int8_t>(v, inv_scale);
                }
                // 相位通道 [4:8]:先 / kPhaseScale 还原弧度
                for (int b = 0; b < kReceivers; ++b) {
                    int src_idx = (b + kReceivers) * (ws * kSubcarriers)
                                  + f * kSubcarriers + sc;
                    int dst_idx = sc * (ws * kChannels) + f * kChannels + (b + kReceivers);
                    float v = static_cast<float>(src[src_idx]) * kPhaseInvScale;
                    v = (v - s_state.norm_mean) / s_state.norm_std;
                    input_ptr[dst_idx] = dl::quantize<int8_t>(v, inv_scale);
                }
            }
        }
    }

    heap_caps_free(amp_filtered);
}

/// 执行一次推理并把结果写入 s_state.last。
static bool run_inference(void)
{
    if (!s_state.model || !s_state.input_tensor || !s_state.output_tensor) {
        return false;
    }

    // PERF: 测量推理耗时, 供上层打印 cost 字段
    int64_t t_start = esp_timer_get_time();
    normalize_and_quantize_input();
    s_state.model->run(s_state.runtime);
    int64_t t_end = esp_timer_get_time();
    s_state.last_infer_cost_us = t_end - t_start;

    int out_size = s_state.output_tensor->get_size();
    if (out_size <= 0) {
        return false;
    }
    // 防御:模型输出维度与 kNumClasses 不一致时取较小者
    int n = (out_size < kNumClasses) ? out_size : kNumClasses;

    float logits[kNumClasses] = {0.0f};
    float scale = DL_SCALE(s_state.output_tensor->get_exponent());
    const int8_t *out_ptr = s_state.output_tensor->get_element_ptr<int8_t>();
    for (int i = 0; i < n; ++i) {
        logits[i] = dl::dequantize<int8_t>(out_ptr[i], scale);
    }
    dl::math::softmax(logits, n);

    int best = 0;
    float best_s = logits[0];
    for (int i = 1; i < n; ++i) {
        if (logits[i] > best_s) {
            best_s = logits[i];
            best = i;
        }
    }
    s_state.last.label      = best;
    s_state.last.score      = best_s;
    s_state.last.label_name = (best >= 0 && best < n) ? csi_posture_label_names[best] : "unknown";
    // 填入完整概率(供 UI / 调试展示)
    for (int i = 0; i < n; ++i) {
        s_state.last.probs[i] = logits[i];
    }
    for (int i = n; i < kNumClasses; ++i) {
        s_state.last.probs[i] = 0.0f;
    }
    return best_s >= kMinScore;
}

} // namespace

extern "C" esp_err_t csi_posture_detect_init(void)
{
    if (s_state.initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!s_mutex) {
        s_mutex = xSemaphoreCreateRecursiveMutex();
        if (!s_mutex) {
            return ESP_ERR_NO_MEM;
        }
    }

    lock();
    memset(&s_state, 0, sizeof(s_state));
    s_state.window_size = kDefaultWin;
    s_state.runtime     = dl::RUNTIME_MODE_SINGLE_CORE;
    // 兼容旧 API 的默认归一化参数(identity),仅在 kUsePerSubcarrierNorm=0 时生效
    s_state.norm_mean   = 0.0f;
    s_state.norm_std    = 1.0f;
    s_state.last_seen_slot = -1;   // 关键: 0 不是 "未到过" 的合法 sentinel
    s_state.mask_started_us = esp_timer_get_time();

    // 1. 加载模型(与 digit_recognizer 同样的位置宏约定)。
    s_state.model = new dl::Model(s_model_path,
                                  static_cast<fbs::model_location_type_t>(CONFIG_CSI_POSTURE_DETECT_MODEL_LOCATION));
    if (s_state.model == nullptr) {
        ESP_LOGE(TAG, "Failed to create dl::Model");
        unlock();
        return ESP_FAIL;
    }
    auto &inputs = s_state.model->get_inputs();
    auto &outputs = s_state.model->get_outputs();
    if (inputs.size() != 1 || outputs.size() != 1) {
        ESP_LOGE(TAG, "Unexpected IO count, in=%u out=%u",
                 (unsigned)inputs.size(), (unsigned)outputs.size());
        delete s_state.model;
        s_state.model = nullptr;
        unlock();
        return ESP_FAIL;
    }
    s_state.input_tensor  = inputs.begin()->second;
    s_state.output_tensor = outputs.begin()->second;

    int expected = kChannels * kSubcarriers * s_state.window_size;
    if (s_state.input_tensor->get_size() != expected) {
        ESP_LOGE(TAG, "Input tensor size %d != expected %d (8ch*57*%d). "
                 "Rebuild training with in_channels=8 or update kChannels.",
                 (int)s_state.input_tensor->get_size(), expected, s_state.window_size);
        delete s_state.model;
        s_state.model = nullptr;
        s_state.input_tensor = nullptr;
        s_state.output_tensor = nullptr;
        unlock();
        return ESP_FAIL;
    }

    int out_size = s_state.output_tensor->get_size();
    if (out_size != kNumClasses) {
        ESP_LOGE(TAG, "Output tensor size %d != expected %d (model is not 4-class, please update)",
                 out_size, kNumClasses);
        delete s_state.model;
        s_state.model = nullptr;
        s_state.input_tensor = nullptr;
        s_state.output_tensor = nullptr;
        unlock();
        return ESP_FAIL;
    }

    // 2. 分配窗口缓冲(int8 原始量化值)。
    // 双通道模型:8 通道 × 57 子载波 × 20 帧 = 9120 字节,仍可放内部 SRAM
    // (ESP32-P4 内部 SRAM 充足)。优先内部 SRAM,SPIRAM 仅作兜底,
    // 避免 SPIRAM 访问慢 10-100x 拖慢 normalize_and_quantize_input。
    s_state.window_buf = static_cast<int8_t *>(
        heap_caps_calloc(expected, sizeof(int8_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (!s_state.window_buf) {
        s_state.window_buf = static_cast<int8_t *>(
            heap_caps_calloc(expected, sizeof(int8_t), MALLOC_CAP_8BIT));
    }
    if (!s_state.window_buf) {
        ESP_LOGE(TAG, "Failed to alloc %d bytes for window", expected);
        delete s_state.model;
        s_state.model = nullptr;
        unlock();
        return ESP_ERR_NO_MEM;
    }

    s_state.last.label      = -1;
    s_state.last.score      = 0.0f;
    s_state.last.label_name = "unknown";
    for (int i = 0; i < kNumClasses; ++i) {
        s_state.last.probs[i] = 0.0f;
    }
    s_state.initialized     = true;

    ESP_LOGI(TAG,
             "csi_posture_detect ready (dual-channel), model=%s in=%s out=%s "
             "window=%d channels=%d (4 amp + 4 phase) classes=%d",
             s_model_path,
            //  dl::shape_to_string(s_state.input_tensor->get_shape()).c_str(),
            //  dl::shape_to_string(s_state.output_tensor->get_shape()).c_str(),
             dl::vector_to_string(s_state.input_tensor->get_shape()).c_str(),
             dl::vector_to_string(s_state.output_tensor->get_shape()).c_str(),//espdl3.3.6版本用
             s_state.window_size,
             kChannels,
             out_size);
    unlock();
    return ESP_OK;
}

extern "C" void csi_posture_detect_deinit(void)
{
    lock();
    if (s_state.model) {
        delete s_state.model;
        s_state.model = nullptr;
    }
    if (s_state.window_buf) {
        free(s_state.window_buf);
        s_state.window_buf = nullptr;
    }
    s_state.input_tensor  = nullptr;
    s_state.output_tensor = nullptr;
    s_state.initialized   = false;
    unlock();
}

extern "C" bool csi_posture_detect_is_ready(void)
{
    bool ok;
    lock();
    ok = s_state.initialized && s_state.model && s_state.window_buf;
    unlock();
    return ok;
}

extern "C" void csi_posture_detect_set_target(const char *target_name)
{
    // 训练模型时已确定目标为 ESP32-P4, 当前无需动态切换。
    // 保留函数以满足头文件声明, 但记录调用便于后续扩展。
    (void)target_name;
    ESP_LOGI(TAG, "set_target(%s) - no-op, fixed at training target (ESP32-P4)", target_name);
}

extern "C" esp_err_t csi_posture_detect_set_normalize(float mean, float std)
{
    if (std <= 0.0f || std > 1000.0f) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    s_state.norm_mean = mean;
    s_state.norm_std  = std;
    unlock();
    ESP_LOGI(TAG, "normalize params overridden: mean=%.4f std=%.4f", mean, std);
    return ESP_OK;
}

extern "C" esp_err_t csi_posture_detect_set_window_size(int size)
{
    if (size <= 0 || size > 200) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    if (s_state.initialized) {
        ESP_LOGW(TAG, "window size can only be changed before init; ignored");
        unlock();
        return ESP_ERR_INVALID_STATE;
    }
    s_state.window_size = size;
    unlock();
    return ESP_OK;
}

extern "C" void csi_posture_detect_reset(void)
{
    lock();
    if (s_state.window_buf) {
        int total = kChannels * kSubcarriers * s_state.window_size;
        memset(s_state.window_buf, 0, total * sizeof(int8_t));
    }
    s_state.frame_cursor    = 0;
    s_state.slots_seen_mask = 0;
    s_state.last_seen_slot  = -1;
    s_state.mask_started_us = esp_timer_get_time();
    s_state.last = {-1, 0.0f, "unknown", {0.0f, 0.0f, 0.0f, 0.0f}};
    for (int b = 0; b < 4; ++b) {
        s_state.board_last_us[b] = 0;
    }
    unlock();
}

extern "C" esp_err_t csi_posture_detect_push_frame(const csi_posture_board_frame_t *board)
{
    if (!board || board->slot_id >= 4 || !board->amp_data) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!csi_posture_detect_is_ready()) {
        return ESP_ERR_INVALID_STATE;
    }

    lock();
    int64_t now_us = esp_timer_get_time();
    s_state.board_last_us[board->slot_id] = now_us;
    s_state.last_frame_us = now_us;

    write_board_slot(s_state.window_buf, board->slot_id, board);

    // 4 板齐一次推进一帧:用 mask 跟踪本帧内已经到过的 slot。
    // 同一 slot 短时间内重复递交只算一次, 直到 4 个不同 slot 都到过才前进 cursor。
    // 同时支持滑动步长 stride:每推 stride 帧触发一次推理(默认 1)。
    if (board->slot_id != s_state.last_seen_slot) {
        s_state.slots_seen_mask |= (int8_t)(1U << board->slot_id);
        s_state.last_seen_slot  = board->slot_id;
    }
    bool mask_full = (s_state.slots_seen_mask == 0x0F);
    // BUG FIX: 原代码同时检查 (now - last_frame_us) 与 (now - mask_started_us),
    // 但 last_frame_us 在每次 push_frame 都更新为 now_us, 导致 (now - last_frame_us)
    // 永远 ≈ 0, mask_timeout 永远为 false, 4 板丢一板时窗口永远不前进。
    // 修复: 只用 mask_started_us(本 mask 周期起始时间)判断超时。
    bool mask_timeout = (s_state.slots_seen_mask != 0) &&
                        ((now_us - s_state.mask_started_us) >= kSlotTimeoutUs);
    if (mask_full || mask_timeout) {
        s_state.slots_seen_mask = 0;
        s_state.frame_cursor++;
        s_state.mask_started_us = now_us;
        s_state.last_seen_slot  = -1;
        if (s_state.frame_cursor >= s_state.window_size) {
            // 推理: 用当前 window_buf 的全部 ws 帧作为输入
            run_inference();

            // 真正的滑动窗口: 推理后把数据左移 kStride 帧, 丢弃最老的 kStride 帧,
            // 保留 (window - stride) 帧作为下一次推理的前段。
            //
            // BUG FIX: 原实现只回退 cursor 到 (window - stride) 而不移位数据,
            // 导致 position 0..(ws-stride-1) 永远是初始化时的数据(85% 输入冻结),
            // 模型每次推理都看到几乎相同的输入, 退化为对单一类别(典型 sitting)
            // 的一致性偏向预测, 且置信度普遍偏低(0.3-0.6)。
            //
            // 与 test_tool/csi_inference.py 的 deque(maxlen=20) + popleft(stride)
            // 行为对齐: 旧帧被丢弃, 新帧从尾部追加, 真正实现滑动窗口语义。
            //
            // 内存布局: [channel][frame][subcarrier] C-order
            //   每通道字节数 = ws * kSubcarriers
            //   左移 = memmove(channel_base, channel_base + shift*kSubcarriers,
            //                  keep*kSubcarriers)
            // 8 通道 × 17 帧 × 57 字节 = 7752 bytes memmove, microseconds 级开销。
            int shift = kStride;
            int keep  = s_state.window_size - shift;
            if (keep < 0) {
                keep = 0;
            }
            if (keep > 0 && shift > 0 && keep < s_state.window_size) {
                size_t frame_bytes     = kSubcarriers * sizeof(int8_t);
                size_t keep_bytes      = (size_t)keep * frame_bytes;
                size_t shift_offset    = (size_t)shift * frame_bytes;
                size_t channel_stride  = (size_t)s_state.window_size * frame_bytes;
                for (int c = 0; c < kChannels; ++c) {
                    int8_t *channel_base = s_state.window_buf + c * channel_stride;
                    // 左移: src = base + shift_offset, dst = base, n = keep_bytes
                    // memmove 支持重叠区域, 安全。
                    memmove(channel_base,
                            channel_base + shift_offset,
                            keep_bytes);
                    // 清零尾部 stride 帧的位置(下一轮写入会覆盖, 但清零可避免
                    // 在 mask_timeout 路径下未填满就推理时残留旧数据干扰)
                    memset(channel_base + keep_bytes, 0,
                           (size_t)shift * frame_bytes);
                }
            }
            // cursor 指向 keep 位置, 下一次写入会从 position keep 开始填新数据
            s_state.frame_cursor = keep;
        }
    }
    unlock();
    return ESP_OK;
}

extern "C" bool csi_posture_detect_get_last_result(csi_posture_result_t *out_result)
{
    if (!out_result) {
        return false;
    }
    lock();
    *out_result = s_state.last;
    bool ok = s_state.last.label >= 0;
    unlock();
    return ok;
}

extern "C" int64_t csi_posture_detect_get_last_infer_cost_us(void)
{
    lock();
    int64_t v = s_state.last_infer_cost_us;
    unlock();
    return v;
}

extern "C" esp_err_t csi_posture_detect_run_window(const int8_t *data,
                                                   int channels,
                                                   int subcarriers,
                                                   int frames,
                                                   csi_posture_result_t *out_result)
{
    if (!data || !out_result || channels != kChannels || subcarriers != kSubcarriers
        || frames != s_state.window_size) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!csi_posture_detect_is_ready()) {
        return ESP_ERR_INVALID_STATE;
    }

    lock();
    int total = kChannels * kSubcarriers * s_state.window_size;
    memcpy(s_state.window_buf, data, total * sizeof(int8_t));
    bool ok = run_inference();
    *out_result = s_state.last;
    unlock();
    return ok ? ESP_OK : ESP_FAIL;
}
