/**
 * @file csi_posture_integration.c
 * @brief USB Host 例程 ↔ csi_posture_detect 组件 之间的胶水层。
 *
 * 数据流:
 *   scb_handle_event_csi(csi_push_record_t)
 *     → csi_posture_integration_submit(rec)
 *         → csi_posture_detect_push_frame(board_frame_t)
 *     → 自动 4 板齐一次 → run_inference → csi_posture_result_t
 *         → printf 一行 [POSTURE] 包含类别、置信度、4 类概率直方图
 *
 * 输出格式与 test_tool 的 PostureView 保持一致,便于在
 * idf monitor 上直接对照查看。
 */

#include "csi_posture_integration.h"

#include <inttypes.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "sdkconfig.h"

static const char *TAG = "posture_int";

/// 训练侧幅值上限(与 ESP-PPQ_test/csi_postureModel/preprocess.py _safe_amplitude 严格一致)
/// NOTE: 训练侧 clip 到 200, 不是 127。若改为 127 会让所有 |amp|>127 的样本被压扁,
/// 与训练分布严重偏移, 导致模型推理结果退化为单一类别(典型: 全 walking)。
#define CSI_AMP_CLIP_MAX  200.0f
/// 幅值 int8 量化比例因子(与相位 kPhaseScale 同样的设计模式):
///   int8_amp = amp_float × CSI_AMP_SCALE, clip[0, 127]
///   amp_float = int8_amp / CSI_AMP_SCALE  (detect 层归一化前还原)
/// 选 127/200 是为了让 [0, 200] 的训练分布恰好填满 int8 的 [0, 127] 正半轴,
/// 与训练侧归一化统计量(amp_mean/amp_std 基于 [0,200] 分布)严格对齐。
#define CSI_AMP_SCALE      (127.0f / 200.0f)   // ≈ 0.635f
#define CSI_AMP_CLIP_INT8  127.0f
/// 子载波数(HT20, 与训练/kSubcarriers 一致)
#define CSI_NUM_SUBCARRIERS 57
/// 相位 int8 量化比例因子(与 csi_posture_detect.cpp kPhaseScale 严格一致)
/// int8_phase = sanitize_phase(atan2(imag,real)) × 40, clip[-127, 127]
#define CSI_PHASE_SCALE    40.0f
#define CSI_PHASE_CLIP_MAX 127.0f

/// 把 S3 推送的 114 字节原始 CSI(real/imag 交替, 各 int8)转换为:
///   - 57 个 int8 幅值: sqrt(imag² + real²),DC=0,clip[0,200]→×(127/200)→[0,127]
///   - 57 个 int8 相位: sanitize_phase(atan2(imag,real)) × 40,DC=0,clip[-127,127]
///
/// 双通道布局与训练侧 preprocess.py extract_features 严格一致:
///   channels [0:4] = 幅值, channels [4:8] = 相位
///
/// 幅值量化策略(与相位 ×40 同构):
///   - 训练侧 _safe_amplitude 把幅值 clip 到 [0, 200];
///   - 这里把 clip 后的 float amp 再乘 CSI_AMP_SCALE=127/200, 把 [0,200]
///     线性映射到 int8 的 [0, 127] 正半轴;
///   - detect 层在 Z-score 归一化前会先 / CSI_AMP_SCALE 还原回 [0, 200] 的
///     训练分布, 与训练侧 amp_mean/amp_std 严格对齐。
///
/// sanitize_phase 实现与训练侧 preprocess.sanitize_phase 一致:
///   对 57 个子载波相位做 1 阶 polyfit,减去线性分量,
///   保留非线性相位变化(携带多径几何信息)。CFO/SFO 引入的线性相位漂移
///   被消除,模型能更稳定地区分姿态。
///
/// @param csi_data   S3 推送的 114 字节原始 CSI
/// @param csi_len    字节数(必须 >= 2*57=114)
/// @param out_amp    输出 57 个 int8 幅值(调用方栈分配)
/// @param out_phase  输出 57 个 int8 相位(调用方栈分配)
/// @return true 转换成功; false 输入异常
static bool csi_raw_to_amp_phase_int8(const uint8_t *csi_data,
                                      uint16_t csi_len,
                                      int8_t *out_amp,
                                      int8_t *out_phase)
{
    if (csi_data == NULL || out_amp == NULL || out_phase == NULL) {
        return false;
    }
    if (csi_len < 2 * CSI_NUM_SUBCARRIERS) {
        // 数据不足 57 个复数, 用 0 填充剩余位置(与 detect 的兜底一致)
        memset(out_amp, 0, CSI_NUM_SUBCARRIERS);
        memset(out_phase, 0, CSI_NUM_SUBCARRIERS);
        if (csi_len < 2) {
            return true;
        }
    }

    // 第 1 步:计算 57 个子载波的 (amplitude, phase)
    float amp_arr[CSI_NUM_SUBCARRIERS];
    float phase_arr[CSI_NUM_SUBCARRIERS];
    for (int i = 0; i < CSI_NUM_SUBCARRIERS; ++i) {
        if ((uint16_t)(2 * i + 1) >= csi_len) {
            amp_arr[i] = 0.0f;
            phase_arr[i] = 0.0f;
            continue;
        }
        // S3 协议: imag 在低字节, real 在高字节, 均为有符号 int8
        int8_t imag = (int8_t)csi_data[2 * i];
        int8_t real = (int8_t)csi_data[2 * i + 1];
        if (i == 0) {
            // DC 子载波置 0(与训练侧 preprocess.py 一致)
            amp_arr[i] = 0.0f;
            phase_arr[i] = 0.0f;
            continue;
        }
        float imag_f = (float)imag;
        float real_f = (float)real;
        // 幅值 = sqrt(imag² + real²)
        float amp = sqrtf(imag_f * imag_f + real_f * real_f);
        if (amp > CSI_AMP_CLIP_MAX) {
            amp = CSI_AMP_CLIP_MAX;
        }
        amp_arr[i] = amp;
        // 相位 = atan2(imag, real) ∈ [-π, π]
        phase_arr[i] = atan2f(imag_f, real_f);
    }

    // 第 2 步:sanitize_phase —— 1 阶 polyfit 减去线性分量(消除 CFO/SFO 漂移)
    // 与训练侧 preprocess.sanitize_phase 严格一致。
    // 使用最小二乘法求解 y = a*x + b,其中 x = 0..56,y = phase_arr
    // 然后 phase_arr[i] -= a*i + b
    {
        const int n = CSI_NUM_SUBCARRIERS;
        float sum_x = 0.0f, sum_y = 0.0f, sum_xy = 0.0f, sum_x2 = 0.0f;
        for (int i = 0; i < n; ++i) {
            float x = (float)i;
            float y = phase_arr[i];
            sum_x  += x;
            sum_y  += y;
            sum_xy += x * y;
            sum_x2 += x * x;
        }
        float denom = (float)n * sum_x2 - sum_x * sum_x;
        float a, b;
        if (fabsf(denom) < 1e-12f) {
            a = 0.0f;
            b = sum_y / (float)n;
        } else {
            a = ((float)n * sum_xy - sum_x * sum_y) / denom;
            b = (sum_y - a * sum_x) / (float)n;
        }
        // 减去线性分量
        for (int i = 0; i < n; ++i) {
            if (i == 0) {
                // DC 保持 0
                continue;
            }
            phase_arr[i] -= (a * (float)i + b);
        }
    }

    // 第 3 步:量化到 int8
    // - 幅值: 已 clip 到 [0, 200], 再 × (127/200) 线性映射到 int8 正半轴 [0, 127]。
    //   与训练侧 _safe_amplitude(amp, 0, 200) + detect 层 / CSI_AMP_SCALE 还原 严格对齐。
    //   注意:绝对不能直接 cast, 否则 >127 的幅值会溢出为负数, 归一化后分布完全错乱。
    // - 相位: sanitize 后残差典型 [-3, 3], × 40 填充 int8 范围
    for (int i = 0; i < CSI_NUM_SUBCARRIERS; ++i) {
        float amp_q = amp_arr[i] * CSI_AMP_SCALE;
        if (amp_q > CSI_AMP_CLIP_INT8)  amp_q = CSI_AMP_CLIP_INT8;
        if (amp_q < 0.0f)               amp_q = 0.0f;
        out_amp[i] = (int8_t)amp_q;
        float ph = phase_arr[i] * CSI_PHASE_SCALE;
        if (ph > CSI_PHASE_CLIP_MAX)  ph = CSI_PHASE_CLIP_MAX;
        if (ph < -CSI_PHASE_CLIP_MAX) ph = -CSI_PHASE_CLIP_MAX;
        out_phase[i] = (int8_t)ph;
    }
    return true;
}

typedef struct {
    bool                 initialized;
    csi_posture_result_t last_result;     // 最近一次打印过的结果
    bool                 has_new;         // 距上次 drain 之后是否产生过新结果
    int64_t              last_infer_us;   // 最近一次推理完成的 esp_timer 时刻
    int64_t              last_print_us;   // 最近一次 printf 的 esp_timer 时刻
    uint32_t             submit_count;    // 已成功 submit 的帧数(去重前)
    uint32_t             infer_count;     // 已完成的推理次数
    uint32_t             print_count;     // 已打印的 [POSTURE] 行数
} posture_state_t;

static posture_state_t   s_state   = {0};
static SemaphoreHandle_t s_mutex   = NULL;

/// score 变化阈值:差值超过该值才视为 label 概率分布发生变化。
/// 典型 empty 场景下连续推理的 score 抖动在 0.005~0.02 之间, 0.05 阈值会
/// 几乎过滤掉所有"label 不变"的输出, 用户感觉"没结果"。调到 0.02 平衡
/// 噪声过滤和可见性。
static const float  kChangeScoreTh   = 0.02f;
/// 最小打印间隔(ms), 防止分数抖动导致连续打印。
static const int64_t kPrintIntervalUs = 200 * 1000;
/// 心跳间隔(ms): 如果距上次打印超过该时间且推理仍在进行, 强制打印一行
/// 当前结果, 让用户能直观判断"系统仍在工作, 只是结果没变"。
static const int64_t kHeartbeatIntervalUs = 5 * 1000 * 1000;

/* lock 改用短超时(20ms)而非 portMAX_DELAY,避免 get_last 在 submit 持锁时
 * 无限等待,导致 lvgl_worker 持 LVGL 锁阻塞 → screen_refresher_task 获取
 * LVGL 锁超时失败("Failed to acquire LVGL lock")。
 * 超时返回 false,调用方按"跳过本次"处理,不影响后续帧/逻辑。 */
static bool lock(void)
{
    if (!s_mutex) return false;
    return xSemaphoreTakeRecursive(s_mutex, pdMS_TO_TICKS(20)) == pdTRUE;
}

static void unlock(void)
{
    if (s_mutex) {
        xSemaphoreGiveRecursive(s_mutex);
    }
}

/// 把 4 类概率格式化成 1 行可视化行(与 test_tool 风格对齐):
///   empty=.04 falling=.87 sitting=.05 walking=.04
static void format_probs_line(const csi_posture_result_t *r, char *buf, size_t cap)
{
    int n = 0;
    int ret;
    ret = snprintf(buf + n, cap - n, "empty=%.3f", r->probs[0]);
    if (ret > 0) n += ret;
    ret = snprintf(buf + n, cap - n, " falling=%.3f", r->probs[1]);
    if (ret > 0) n += ret;
    ret = snprintf(buf + n, cap - n, " sitting=%.3f", r->probs[2]);
    if (ret > 0) n += ret;
    ret = snprintf(buf + n, cap - n, " walking=%.3f", r->probs[3]);
    if (ret > 0) n += ret;
}

/// 输出统一的 [POSTURE] 行: #N label=… score=… cost=Nus empty=… falling=… sitting=… walking=…
static void print_posture_line(uint32_t seq,
                               const csi_posture_result_t *r,
                               int64_t cost_us)
{
    char probs[200];
    format_probs_line(r, probs, sizeof(probs));
    ESP_LOGI(TAG, "#%" PRIu32 " label=%s score=%.3f cost=%" PRId64 "us %s",
             seq,
             r->label_name,
             r->score,
             cost_us,
             probs);
}

esp_err_t csi_posture_integration_init(void)
{
    if (s_state.initialized) {
        return ESP_OK;
    }
    if (!s_mutex) {
        s_mutex = xSemaphoreCreateRecursiveMutex();
        if (!s_mutex) {
            return ESP_ERR_NO_MEM;
        }
    }

    esp_err_t err = csi_posture_detect_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "csi_posture_detect_init failed: %s", esp_err_to_name(err));
        return err;
    }
    if (!csi_posture_detect_is_ready()) {
        ESP_LOGE(TAG, "csi_posture_detect not ready after init");
        csi_posture_detect_deinit();
        return ESP_FAIL;
    }

    memset(&s_state, 0, sizeof(s_state));
    s_state.last_result.label      = -1;
    s_state.last_result.score      = 0.0f;
    s_state.last_result.label_name = "unknown";
    for (int i = 0; i < CSI_POSTURE_NUM_CLASSES; ++i) {
        s_state.last_result.probs[i] = 0.0f;
    }
    s_state.initialized = true;

    ESP_LOGI(TAG,
             "posture integration ready (dual-channel 8ch, 4-class: empty/falling/sitting/walking)");
#if CONFIG_CSI_POSTURE_DETECT_USE_PER_SUBCARRIER_NORM
    ESP_LOGI(TAG, "  norm = per-subcarrier Z-score (amp + phase, match training)");
#else
    ESP_LOGI(TAG, "  norm = global identity (debug mode)");
#endif
    ESP_LOGI(TAG, "  window=%d stride=%d slot_timeout=%dms phase_scale=40",
             CONFIG_CSI_POSTURE_DETECT_INFERENCE_WINDOW,
             CONFIG_CSI_POSTURE_DETECT_INFERENCE_STRIDE,
             CONFIG_CSI_POSTURE_DETECT_SLOT_TIMEOUT_MS);
    return ESP_OK;
}

void csi_posture_integration_deinit(void)
{
    if (!lock()) return;
    if (s_state.initialized) {
        csi_posture_detect_deinit();
    }
    s_state.initialized = false;
    s_state.has_new     = false;
    unlock();
    if (s_mutex) {
        vSemaphoreDelete(s_mutex);
        s_mutex = NULL;
    }
}

bool csi_posture_integration_is_ready(void)
{
    bool ok = false;
    if (lock()) {
        ok = s_state.initialized && csi_posture_detect_is_ready();
        unlock();
    }
    return ok;
}

esp_err_t csi_posture_integration_submit(const csi_push_record_t *rec)
{
    if (!csi_posture_integration_is_ready()) {
        return ESP_ERR_INVALID_STATE;
    }
    if (rec == NULL || rec->csi_data == NULL || rec->csi_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (rec->slot >= 4) {
        return ESP_ERR_INVALID_ARG;
    }
    if (rec->csi_len > 255) {
        // 防御:过长的 CSI 直接拒绝
        return ESP_ERR_INVALID_ARG;
    }

    // 把 S3 推送的 114 字节 real/imag 同时转换为 57 个 int8 幅值 + 57 个 int8 相位
    // (与训练侧 preprocess.py extract_features 对齐:amp + sanitize_phase)
    int8_t amp_buf[CSI_NUM_SUBCARRIERS];
    int8_t phase_buf[CSI_NUM_SUBCARRIERS];
    if (!csi_raw_to_amp_phase_int8(rec->csi_data, rec->csi_len, amp_buf, phase_buf)) {
        return ESP_ERR_INVALID_ARG;
    }

    csi_posture_board_frame_t bf = {
        .slot_id    = rec->slot,
        .amp_data   = amp_buf,
        .phase_data = phase_buf,
    };
    esp_err_t err = csi_posture_detect_push_frame(&bf);
    if (err != ESP_OK) {
        return err;
    }

    if (!lock()) {
        /* csi mutex 超时(20ms):get_last 持锁中,跳过本次状态更新
         * 帧已推入推理队列(csi_posture_detect_push_frame 成功),不影响推理 */
        return ESP_ERR_TIMEOUT;
    }
    s_state.submit_count++;

    // 拉取最近一次结果: 如果是新触发的推理, has_new=true 并打印。
    csi_posture_result_t now;
    if (csi_posture_detect_get_last_result(&now)) {
        bool label_changed = (now.label != s_state.last_result.label);
        float score_diff   = (now.score > s_state.last_result.score)
                                 ? (now.score - s_state.last_result.score)
                                 : (s_state.last_result.score - now.score);
        bool score_changed = (score_diff >= kChangeScoreTh);
        bool first_valid   = (s_state.last_result.label < 0);
        int64_t now_us     = esp_timer_get_time();
        bool throttle_ok   = (now_us - s_state.last_print_us) >= kPrintIntervalUs;
        // heartbeat: 长时间无输出时强制打印, 让用户知道系统仍在工作
        // 不应受 throttle_ok 限制(否则 heartbeat 永远不触发)
        bool heartbeat     = (s_state.last_print_us > 0)
                                 && ((now_us - s_state.last_print_us) >= kHeartbeatIntervalUs);

        // 首次有效结果: 立即打印, 让用户看到窗口已填满、模型已工作。
        // 后续推理: score / label 变化 OR 心跳超时 都会打印。
        int64_t infer_cost_us = csi_posture_detect_get_last_infer_cost_us();
        if (first_valid) {
            s_state.last_result   = now;
            s_state.last_infer_us = now_us;
            s_state.last_print_us = now_us;
            s_state.has_new       = true;
            s_state.print_count++;
            s_state.infer_count++;
            print_posture_line(s_state.print_count, &now, infer_cost_us);
        } else if (label_changed || score_changed) {
            s_state.infer_count++;
            if (throttle_ok) {
                s_state.last_result   = now;
                s_state.last_infer_us = now_us;
                s_state.last_print_us = now_us;
                s_state.has_new       = true;
                s_state.print_count++;
                print_posture_line(s_state.print_count, &now, infer_cost_us);
            }
        } else if (heartbeat) {
            // heartbeat 绕过 throttle, 直接打印
            s_state.infer_count++;
            s_state.last_result   = now;
            s_state.last_infer_us = now_us;
            s_state.last_print_us = now_us;
            s_state.has_new       = true;
            s_state.print_count++;
            print_posture_line(s_state.print_count, &now, infer_cost_us);
        }
    }
    unlock();
    return ESP_OK;
}

bool csi_posture_integration_get_last(csi_posture_result_t *out_result,
                                      bool *has_new)
{
    if (!out_result) {
        return false;
    }
    /* 短超时(20ms):若 submit 持锁,返回 false 让调用方跳过本次
     * (monitor_timer_cb 收到 false 不触发弹窗逻辑,不影响安全检测) */
    if (!lock()) {
        return false;
    }
    *out_result = s_state.last_result;
    if (has_new) {
        *has_new = s_state.has_new;
    }
    s_state.has_new = false;   // 取出后清除
    unlock();
    return s_state.last_result.label >= 0;
}

void csi_posture_integration_reset_result(void)
{
    if (!lock()) return;
    s_state.last_result.label      = -1;
    s_state.last_result.score      = 0.0f;
    s_state.last_result.label_name = "unknown";
    for (int i = 0; i < CSI_POSTURE_NUM_CLASSES; ++i) {
        s_state.last_result.probs[i] = 0.0f;
    }
    s_state.has_new     = false;
    s_state.last_infer_us = 0;
    s_state.last_print_us = 0;
    unlock();
}

void csi_posture_integration_set_last(const csi_posture_result_t *result)
{
    if (!result) {
        return;
    }
    if (!lock()) return;
    s_state.last_result = *result;
    s_state.has_new     = true;
    unlock();
}
