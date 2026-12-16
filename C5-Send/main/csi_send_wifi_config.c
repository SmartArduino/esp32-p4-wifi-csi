#include "csi_send_wifi_config.h"

#include "esp_check.h"
#include "esp_log.h"

static const char *TAG = "csi_send_cfg";

/**
 * @brief 根据配置带宽推导 Wi-Fi 副信道模式。
 *
 * HT20 不存在副信道，因此返回 `WIFI_SECOND_CHAN_NONE`；HT40 则沿用
 * 当前工程原有的副信道在主信道下方的策略，便于与现有接收端保持一致。
 *
 * @param[in] bandwidth 用户选择的工作带宽
 *
 * @return `WIFI_SECOND_CHAN_NONE` 或 `WIFI_SECOND_CHAN_BELOW`
 */
static wifi_second_chan_t csi_send_get_second_channel(const csi_send_host_config_t *config,
                                                      wifi_bandwidth_t bandwidth)
{
    if (bandwidth == WIFI_BW20) {
        return WIFI_SECOND_CHAN_NONE;
    }

    if (config->second_channel == CSI_SEND_HOST_SECOND_CHAN_ABOVE) {
        return WIFI_SECOND_CHAN_ABOVE;
    }

    return WIFI_SECOND_CHAN_BELOW;
}

/**
 * @brief 校验控制面配置是否可被当前驱动接受。
 *
 * 目前最关键的限制是 11AX 只能配合 HT20。这里在启动早期主动拦截，
 * 比等到 `esp_wifi_set_bandwidths()` 返回错误更容易排查。
 *
 * @return
 *      - ESP_OK: 配置合法
 *      - ESP_ERR_INVALID_ARG: 配置存在非法组合
 */
static esp_err_t csi_send_validate_runtime_source_config(const csi_send_host_config_t *config)
{
    char error_buffer[96] = {0};

    if (config == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t ret = csi_send_host_config_validate(config, error_buffer, sizeof(error_buffer));
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "invalid sender Wi-Fi configuration: %s", error_buffer);
        return ESP_ERR_INVALID_ARG;
    }

    return ESP_OK;
}

esp_err_t csi_send_wifi_get_runtime_config(const csi_send_host_config_t *source_config,
                                           csi_send_wifi_runtime_config_t *config)
{
    wifi_bandwidth_t bandwidth;
    uint8_t protocol;

    if (source_config == NULL || config == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    ESP_RETURN_ON_ERROR(csi_send_validate_runtime_source_config(source_config),
                        TAG,
                        "invalid sender Wi-Fi configuration");

    bandwidth = (source_config->bandwidth == CSI_SEND_HOST_WIFI_BANDWIDTH_HT20) ? WIFI_BW20 : WIFI_BW40;
    protocol = WIFI_PROTOCOL_11N;
    if (source_config->enable_11ax) {
        protocol |= WIFI_PROTOCOL_11AX;
    }

    config->channel = source_config->channel;
    config->band_mode = (source_config->wifi_band == CSI_SEND_HOST_WIFI_BAND_2G)
                         ? WIFI_BAND_MODE_2G_ONLY
                         : WIFI_BAND_MODE_5G_ONLY;
    config->bandwidth_2g = bandwidth;
    config->bandwidth_5g = bandwidth;
    config->protocol_2g = protocol;
    config->protocol_5g = protocol;
    config->second_channel = csi_send_get_second_channel(source_config, bandwidth);
    config->esp_now_phymode = source_config->enable_11ax ? WIFI_PHY_MODE_HE20 :
            ((bandwidth == WIFI_BW20) ? WIFI_PHY_MODE_HT20 : WIFI_PHY_MODE_HT40);
    config->esp_now_rate = WIFI_PHY_RATE_MCS0_LGI;
    config->send_frequency_hz = source_config->send_frequency_hz;
    memcpy(config->device_mac, source_config->device_mac, sizeof(config->device_mac));

    return ESP_OK;
}
