#include "c5_board_identity.h"

#include <inttypes.h>
#include <string.h>

#include "esp_log.h"
#include "esp_mac.h"

#include "board_config.h"

static const char *TAG = "c5_board_id";
static bool s_initialized = false;
static bool s_use_configured_self_mac = false;
static uint64_t s_board_uid = 0;
static uint8_t s_default_efuse_mac[6] = {0};
static uint8_t s_wifi_self_mac[6] = {0};
static uint8_t s_fake_source_mac[6] = {0};

/**
 * @brief 将 6 字节 MAC 编码为 `uint64_t` 低 48 位。
 *
 * @param[in] mac 输入 MAC
 *
 * @return 编码后的 48 位唯一标识
 */
static uint64_t c5_board_identity_mac_to_uid(const uint8_t mac[6])
{
    return ((uint64_t)mac[0] << 40)
           | ((uint64_t)mac[1] << 32)
           | ((uint64_t)mac[2] << 24)
           | ((uint64_t)mac[3] << 16)
           | ((uint64_t)mac[4] << 8)
           | (uint64_t)mac[5];
}

esp_err_t c5_board_identity_init(void)
{
    static const uint8_t configured_self_mac[6] = C5_RECEIVER_CONFIGURED_SELF_MAC;
    esp_err_t ret;

    ret = esp_read_mac(s_default_efuse_mac, ESP_MAC_EFUSE_FACTORY);
    if (ret != ESP_OK) {
        return ret;
    }

    s_use_configured_self_mac = (C5_RECEIVER_SELF_MAC_MODE == C5_RECEIVER_SELF_MAC_MODE_CONFIGURED);

    if (s_use_configured_self_mac) {
        memcpy(s_wifi_self_mac, configured_self_mac, sizeof(s_wifi_self_mac));
    } else {
        ret = esp_read_mac(s_wifi_self_mac, ESP_MAC_WIFI_STA);
        if (ret != ESP_OK) {
            return ret;
        }
    }

    /*
     * `board_uid` 必须跟随当前板实际使用的 Wi-Fi STA MAC。
     *
     * ESP32-C5 支持 IEEE 802.15.4，`esp_efuse_mac_get_default()` 在这类
     * 目标上可能返回插入 MAC_EXT 后的 8 字节 EUI-64 形式，不适合直接
     * 填进 6 字节缓冲区再作为板身份使用。这里使用运行期 Wi-Fi STA MAC，
     * 与日志中的 self_mac 保持一致，也更符合“这块接收板是谁”的含义。
     */
    s_board_uid = c5_board_identity_mac_to_uid(s_wifi_self_mac);

    s_fake_source_mac[0] = 0x02;
    memcpy(&s_fake_source_mac[1], &s_wifi_self_mac[1], sizeof(s_fake_source_mac) - 1U);

    s_initialized = true;
    ESP_LOGI(TAG,
             "identity ready board_uid=0x%012" PRIx64 " uid_source=wifi_sta_mac efuse_factory="
             MACSTR " wifi_self=" MACSTR " self_mac_mode=%s",
             s_board_uid,
             MAC2STR(s_default_efuse_mac),
             MAC2STR(s_wifi_self_mac),
             s_use_configured_self_mac ? "configured" : "unique");
    return ESP_OK;
}

uint64_t c5_board_identity_get_board_uid(void)
{
    return s_initialized ? s_board_uid : 0;
}

uint8_t c5_board_identity_get_compat_device_id(void)
{
    return (uint8_t)(c5_board_identity_get_board_uid() & 0xFFU);
}

void c5_board_identity_get_wifi_self_mac(uint8_t mac[6])
{
    if (mac == NULL) {
        return;
    }

    memcpy(mac, s_wifi_self_mac, sizeof(s_wifi_self_mac));
}

bool c5_board_identity_uses_configured_self_mac(void)
{
    return s_use_configured_self_mac;
}

void c5_board_identity_get_fake_source_mac(uint8_t mac[6])
{
    if (mac == NULL) {
        return;
    }

    memcpy(mac, s_fake_source_mac, sizeof(s_fake_source_mac));
}
