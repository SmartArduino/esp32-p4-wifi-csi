/**
 * @file alarm_buzzer.c
 * @brief 基于 ES8311 codec + I2S 的报警蜂鸣实现
 *
 * 设计要点:
 *  - 懒加载: 首次 alarm_buzzer_start 时才调用 bsp_audio_codec_speaker_init,
 *    避免 boot 期与 WiFi/SNTP 竞争 I2C 总线
 *  - 正弦波 PCM 生成: 22050Hz / mono / 16bit,1kHz 频率,相位累加器避免周期不整除
 *  - 模式:
 *      SEDENTARY: 500ms on / 1500ms off,音量 60%(节奏舒缓)
 *      FALL:      200ms on / 200ms off,音量 100%(急促高响)
 *  - 停止时关闭 codec 释放 DMA,handle 保留供下次复用
 *  - start 已运行时先 stop 再以新模式重启,避免双任务竞争
 */

#include "alarm_buzzer.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "esp_codec_dev.h"
#include "bsp/esp32_p4_function_ev_board.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"

static const char *TAG = "alarm_buzz";

/* === 音频参数 === */
#define AB_SAMPLE_RATE       22050    /* 与 BSP_I2S_DUPLEX_MONO_CFG 默认对齐 */
#define AB_FREQ_HZ           1000     /* 1kHz 蜂鸣 */
#define AB_CHUNK_SAMPLES     1024     /* 每次 write 的采样数,2KB 16-bit */

/* === 模式参数 === */
typedef struct {
    uint32_t on_ms;
    uint32_t off_ms;
    int      volume_pct;
} alarm_pattern_t;

static const alarm_pattern_t s_patterns[] = {
    [ALARM_MODE_SEDENTARY] = { .on_ms = 500, .off_ms = 1500, .volume_pct = 60 },
    [ALARM_MODE_FALL]      = { .on_ms = 200, .off_ms = 200,  .volume_pct = 100 },
};

/* === 状态 === */
static SemaphoreHandle_t       s_mutex       = NULL;
static esp_codec_dev_handle_t  s_codec_handle = NULL;
static bool                    s_codec_inited = false;
static volatile bool           s_running      = false;
static TaskHandle_t            s_task_handle  = NULL;
static alarm_mode_t            s_cur_mode     = ALARM_MODE_SEDENTARY;

/* === 内部:确保 codec 已初始化(懒加载) === */
static esp_err_t ensure_codec_inited(void)
{
    if (s_codec_inited && s_codec_handle) {
        return ESP_OK;
    }
    ESP_LOGI(TAG, "lazy-init codec (first start)");
    s_codec_handle = bsp_audio_codec_speaker_init();
    if (s_codec_handle == NULL) {
        ESP_LOGE(TAG, "bsp_audio_codec_speaker_init failed");
        return ESP_FAIL;
    }
    s_codec_inited = true;
    return ESP_OK;
}

/* === 内部:填充正弦波 chunk === */
static void fill_sine(int16_t *buf, int n, float phase, float phase_inc, int16_t amplitude)
{
    for (int i = 0; i < n; i++) {
        float s = sinf(phase);
        buf[i] = (int16_t)(s * amplitude);
        phase += phase_inc;
        if (phase >= 2.0f * (float)M_PI) {
            phase -= 2.0f * (float)M_PI;
        }
    }
}

/* === 蜂鸣任务 === */
static void alarm_task(void *pv)
{
    const alarm_pattern_t *pat = &s_patterns[s_cur_mode];
    ESP_LOGI(TAG, "alarm task start: mode=%d on=%lums off=%lums vol=%d%%",
             (int)s_cur_mode, (unsigned long)pat->on_ms, (unsigned long)pat->off_ms,
             pat->volume_pct);

    /* 1) 打开 codec + 设置音量 */
    esp_codec_dev_sample_info_t fs = {
        .sample_rate     = AB_SAMPLE_RATE,
        .channel         = 1,
        .bits_per_sample = 16,
    };
    int rc = esp_codec_dev_open(s_codec_handle, &fs);
    if (rc != 0) {
        ESP_LOGE(TAG, "codec open failed: %d", rc);
        s_running = false;
        s_task_handle = NULL;
        vTaskDelete(NULL);
        return;
    }
    esp_codec_dev_set_out_vol(s_codec_handle, pat->volume_pct);

    /* 2) 分配 chunk buffer(内部 SRAM,保证 DMA 兼容) */
    int16_t *chunk = (int16_t *)malloc(AB_CHUNK_SAMPLES * sizeof(int16_t));
    if (chunk == NULL) {
        ESP_LOGE(TAG, "chunk malloc failed");
        esp_codec_dev_close(s_codec_handle);
        s_running = false;
        s_task_handle = NULL;
        vTaskDelete(NULL);
        return;
    }

    /* 3) 相位累加器:1kHz 在 22050Hz 采样率下非整周期,用 float 平滑处理 */
    const float phase_inc = 2.0f * (float)M_PI * AB_FREQ_HZ / (float)AB_SAMPLE_RATE;
    float phase = 0.0f;
    const int16_t amplitude = 32767;  /* 全幅,音量由 codec vol 控制 */

    /* 4) 主循环:on 阶段写正弦波,off 阶段写静音 */
    while (s_running) {
        /* ON 阶段 */
        int on_samples_total = (int)((uint64_t)pat->on_ms * AB_SAMPLE_RATE / 1000);
        int written = 0;
        while (s_running && written < on_samples_total) {
            int n = AB_CHUNK_SAMPLES;
            if (written + n > on_samples_total) {
                n = on_samples_total - written;
            }
            fill_sine(chunk, n, phase, phase_inc, amplitude);
            /* 推进相位(填的是 n 个样本,但 chunk 内相位连续) */
            phase += phase_inc * (float)n;
            while (phase >= 2.0f * (float)M_PI) phase -= 2.0f * (float)M_PI;

            int wrc = esp_codec_dev_write(s_codec_handle, chunk, n * sizeof(int16_t));
            if (wrc != 0) {
                ESP_LOGW(TAG, "codec write err: %d", wrc);
                break;
            }
            written += n;
        }

        /* OFF 阶段:写静音(保持 codec open 避免 click,且 DMA 持续供数据) */
        if (!s_running) break;
        memset(chunk, 0, AB_CHUNK_SAMPLES * sizeof(int16_t));
        int off_samples_total = (int)((uint64_t)pat->off_ms * AB_SAMPLE_RATE / 1000);
        written = 0;
        while (s_running && written < off_samples_total) {
            int n = AB_CHUNK_SAMPLES;
            if (written + n > off_samples_total) {
                n = off_samples_total - written;
            }
            int wrc = esp_codec_dev_write(s_codec_handle, chunk, n * sizeof(int16_t));
            if (wrc != 0) {
                ESP_LOGW(TAG, "codec write(silence) err: %d", wrc);
                break;
            }
            written += n;
        }
    }

    /* 5) 清理 */
    free(chunk);
    esp_codec_dev_close(s_codec_handle);
    ESP_LOGI(TAG, "alarm task exit");
    s_task_handle = NULL;
    s_running = false;
    vTaskDelete(NULL);
}

/* === 公开 API === */

esp_err_t alarm_buzzer_init(void)
{
    if (s_mutex == NULL) {
        s_mutex = xSemaphoreCreateMutex();
        if (s_mutex == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    return ESP_OK;
}

esp_err_t alarm_buzzer_start(alarm_mode_t mode)
{
    if (s_mutex == NULL) {
        /* 允许未 init 直接 start,自动初始化 */
        esp_err_t e = alarm_buzzer_init();
        if (e != ESP_OK) return e;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    /* 已在跑同模式:直接返回,避免抖动 */
    if (s_running && s_task_handle != NULL && s_cur_mode == mode) {
        xSemaphoreGive(s_mutex);
        return ESP_OK;
    }
    /* 已在跑但模式不同:先停 */
    if (s_running) {
        s_running = false;
        /* 等任务退出(最多 300ms) */
        int waited = 0;
        while (s_task_handle != NULL && waited < 300) {
            xSemaphoreGive(s_mutex);
            vTaskDelay(pdMS_TO_TICKS(20));
            xSemaphoreTake(s_mutex, portMAX_DELAY);
            waited += 20;
        }
        if (s_task_handle != NULL) {
            vTaskDelete(s_task_handle);
            s_task_handle = NULL;
        }
    }

    /* 懒加载 codec */
    esp_err_t err = ensure_codec_inited();
    if (err != ESP_OK) {
        xSemaphoreGive(s_mutex);
        return err;
    }

    s_cur_mode = mode;
    s_running = true;
    BaseType_t ok = xTaskCreate(alarm_task, "alarm_buzz", 4096, NULL, 4, &s_task_handle);
    if (ok != pdPASS) {
        s_running = false;
        s_task_handle = NULL;
        xSemaphoreGive(s_mutex);
        ESP_LOGE(TAG, "create alarm task failed");
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreGive(s_mutex);
    return ESP_OK;
}

void alarm_buzzer_stop(void)
{
    if (s_mutex == NULL) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (!s_running) {
        xSemaphoreGive(s_mutex);
        return;
    }
    s_running = false;
    int waited = 0;
    while (s_task_handle != NULL && waited < 300) {
        xSemaphoreGive(s_mutex);
        vTaskDelay(pdMS_TO_TICKS(20));
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        waited += 20;
    }
    if (s_task_handle != NULL) {
        vTaskDelete(s_task_handle);
        s_task_handle = NULL;
    }
    xSemaphoreGive(s_mutex);
}

bool alarm_buzzer_is_running(void)
{
    return s_running;
}
