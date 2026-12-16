#include "spi_link.h"

#include <string.h>

#include "driver/spi_master.h"
#include "driver/spi_slave.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "rom/ets_sys.h"

typedef enum {
    SPI_LINK_SLAVE_PHASE_WAIT_COMMAND = 0,
    SPI_LINK_SLAVE_PHASE_SEND_RESPONSE = 1,
} spi_link_slave_phase_t;

typedef struct {
    bool started;
    spi_link_slave_config_t config;
    spi_link_slave_on_request_fn on_request;
    void *context;
    size_t pending_response_len;
} spi_link_slave_context_t;

static const char *MASTER_TAG = "spi_link_master";
static const char *SLAVE_TAG = "spi_link_slave";

static spi_link_slave_context_t s_slave_context = {0};
static DMA_ATTR uint8_t s_slave_command_tx[SPI_LINK_MAX_TRANSFER_CAPACITY];
static DMA_ATTR uint8_t s_slave_command_rx[SPI_LINK_MAX_TRANSFER_CAPACITY];
static DMA_ATTR uint8_t s_slave_response_tx[SPI_LINK_MAX_TRANSFER_CAPACITY];
static DMA_ATTR uint8_t s_slave_response_rx[SPI_LINK_MAX_TRANSFER_CAPACITY];
static StackType_t s_slave_task_stack[4096];
static StaticTask_t s_slave_task_buffer;

static inline size_t spi_link_align4(size_t value)
{
    return (value + 3U) & ~((size_t)3U);
}

/**
 * @brief 判断当前事务收到的字节流是否全为 0。
 *
 * 两阶段 SPI 交互中，主机在“取响应”事务里会发送一段全 0 占位数据。
 * 如果该事务误落到了从机的“等待命令”相位，就不应再把这段占位流
 * 上送给业务层，否则业务层会把它识别成坏命令并额外生成一条错误响应，
 * 从而把一次偶发错位放大成持续性的相位锁死。
 *
 * @param[in] buffer 待检查缓冲区
 * @param[in] len 当前事务实际收到的字节数
 *
 * @return
 *      - true: 缓冲区为空或所有字节均为 0
 *      - false: 缓冲区中至少存在一个非 0 字节
 */
static bool spi_link_buffer_is_all_zero(const uint8_t *buffer, size_t len)
{
    if (buffer == NULL || len == 0) {
        return true;
    }

    for (size_t i = 0; i < len; ++i) {
        if (buffer[i] != 0) {
            return false;
        }
    }

    return true;
}

/**
 * @brief 调用上层请求回调并生成下一条待发送响应。
 *
 * 该辅助函数同时服务于两个场景：
 * - 正常命令相位下，从主机收到一条新请求
 * - 响应相位下，主机因前一条事务失步而“提前”送来了下一条请求
 *
 * 后者是本次修复“全 0 锁死”的关键：一旦从机在发送响应相位观察到
 * 非零字节流，就尝试把它直接当作下一条命令处理，而不是简单丢弃。
 *
 * @param[in] request 请求缓冲区
 * @param[in] request_len 当前事务实际收到的请求长度
 * @param[in] phase_name 当前处理发生时的相位名称，仅用于日志
 */
static void spi_link_slave_prepare_response(const uint8_t *request, size_t request_len,
                                            const char *phase_name)
{
    size_t response_len = 0;
    esp_err_t ret;

    memset(s_slave_response_tx, 0, sizeof(s_slave_response_tx));
    ret = s_slave_context.on_request(s_slave_context.context,
                                     request,
                                     request_len,
                                     s_slave_response_tx,
                                     s_slave_context.config.transfer_capacity,
                                     &response_len);
    if (ret != ESP_OK) {
        ESP_LOGW(SLAVE_TAG, "on_request failed in %s: %s",
                 phase_name != NULL ? phase_name : "unknown",
                 esp_err_to_name(ret));
        response_len = 4U;
    }

    if (response_len == 0 || response_len > s_slave_context.config.transfer_capacity) {
        ESP_LOGW(SLAVE_TAG, "invalid response_len=%u in %s",
                 (unsigned)response_len,
                 phase_name != NULL ? phase_name : "unknown");
        response_len = 4U;
    }

    s_slave_context.pending_response_len = response_len;
}

static esp_err_t spi_link_master_transfer_with_select(spi_link_master_t *master, uint8_t device_id,
                                                       const void *tx_data, void *rx_data, size_t len)
{
    esp_err_t ret = master->config.select_device(master->config.context, device_id);
    if (ret != ESP_OK) {
        return ret;
    }

    ret = master->config.transfer_bytes(master->config.context, tx_data, rx_data, len);

    esp_err_t deselect_ret = master->config.deselect_all(master->config.context);
    if (ret != ESP_OK) {
        return ret;
    }

    return deselect_ret;
}

esp_err_t spi_link_master_init(spi_link_master_t *master, const spi_link_master_config_t *config)
{
    if (master == NULL || config == NULL || config->select_device == NULL
            || config->deselect_all == NULL || config->transfer_bytes == NULL
            || config->transfer_capacity == 0 || config->transfer_capacity > SPI_LINK_MAX_TRANSFER_CAPACITY) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(master, 0, sizeof(*master));
    master->config = *config;
    master->initialized = true;
    return ESP_OK;
}

esp_err_t spi_link_master_exchange(spi_link_master_t *master, uint8_t device_id,
                                   const void *request, size_t request_len,
                                   void *response, size_t response_len)
{
    size_t request_fetch_len;
    size_t response_fetch_len;
    esp_err_t ret;

    if (master == NULL || !master->initialized || request == NULL || request_len == 0
            || response == NULL || response_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    request_fetch_len = spi_link_align4(request_len);
    response_fetch_len = spi_link_align4(response_len);

    if (request_fetch_len > master->config.transfer_capacity
            || response_fetch_len > master->config.transfer_capacity) {
        return ESP_ERR_INVALID_SIZE;
    }

    memset(master->tx_buffer, 0, master->config.transfer_capacity);
    memset(master->rx_buffer, 0, master->config.transfer_capacity);
    memcpy(master->tx_buffer, request, request_len);

    ret = spi_link_master_transfer_with_select(master, device_id,
                                               master->tx_buffer, master->rx_buffer, request_fetch_len);
    if (ret != ESP_OK) {
        return ret;
    }

    ets_delay_us(master->config.response_gap_us > 0
                     ? master->config.response_gap_us
                     : SPI_LINK_DEFAULT_RESPONSE_GAP_US);

    memset(master->tx_buffer, 0, master->config.transfer_capacity);
    memset(master->rx_buffer, 0, master->config.transfer_capacity);

    ret = spi_link_master_transfer_with_select(master, device_id,
                                               master->tx_buffer, master->rx_buffer, response_fetch_len);
    if (ret != ESP_OK) {
        return ret;
    }

    memcpy(response, master->rx_buffer, response_len);
    return ESP_OK;
}

esp_err_t spi_link_master_fetch_response(spi_link_master_t *master, uint8_t device_id,
                                         void *response, size_t response_len)
{
    size_t response_fetch_len;
    esp_err_t ret;

    if (master == NULL || !master->initialized || response == NULL || response_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    response_fetch_len = spi_link_align4(response_len);
    if (response_fetch_len > master->config.transfer_capacity) {
        return ESP_ERR_INVALID_SIZE;
    }

    memset(master->tx_buffer, 0, master->config.transfer_capacity);
    memset(master->rx_buffer, 0, master->config.transfer_capacity);

    ret = spi_link_master_transfer_with_select(master, device_id,
                                               master->tx_buffer,
                                               master->rx_buffer,
                                               response_fetch_len);
    if (ret != ESP_OK) {
        return ret;
    }

    memcpy(response, master->rx_buffer, response_len);
    return ESP_OK;
}

static void spi_link_slave_task(void *arg)
{
    spi_slave_transaction_t transaction = {
        .length = spi_link_align4(s_slave_context.config.command_length) * 8U,
        .tx_buffer = NULL,
        .rx_buffer = NULL,
    };
    spi_link_slave_phase_t phase = SPI_LINK_SLAVE_PHASE_WAIT_COMMAND;

    (void)arg;
    memset(s_slave_response_tx, 0, sizeof(s_slave_response_tx));
    s_slave_context.pending_response_len = 4U;

    while (true) {
        memset(s_slave_command_rx, 0, sizeof(s_slave_command_rx));
        memset(s_slave_response_rx, 0, sizeof(s_slave_response_rx));

        if (phase == SPI_LINK_SLAVE_PHASE_WAIT_COMMAND) {
            transaction.length = spi_link_align4(s_slave_context.config.command_length) * 8U;
            transaction.tx_buffer = s_slave_command_tx;
            transaction.rx_buffer = s_slave_command_rx;
            memset(s_slave_command_tx, 0, sizeof(s_slave_command_tx));
        } else {
            transaction.length = spi_link_align4(s_slave_context.pending_response_len) * 8U;
            transaction.tx_buffer = s_slave_response_tx;
            transaction.rx_buffer = s_slave_response_rx;
        }

        esp_err_t ret = spi_slave_transmit(s_slave_context.config.host_id, &transaction, portMAX_DELAY);
        if (ret != ESP_OK) {
            ESP_LOGE(SLAVE_TAG, "spi_slave_transmit failed: %s", esp_err_to_name(ret));
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        if (phase == SPI_LINK_SLAVE_PHASE_WAIT_COMMAND) {
            size_t request_len = transaction.trans_len / 8U;
            if (spi_link_buffer_is_all_zero(s_slave_command_rx, request_len)) {
                phase = SPI_LINK_SLAVE_PHASE_WAIT_COMMAND;
                continue;
            }

            spi_link_slave_prepare_response(s_slave_command_rx, request_len, "WAIT_COMMAND");
            phase = SPI_LINK_SLAVE_PHASE_SEND_RESPONSE;
        } else {
            size_t request_len = transaction.trans_len / 8U;

            if (spi_link_buffer_is_all_zero(s_slave_response_rx, request_len)) {
                phase = SPI_LINK_SLAVE_PHASE_WAIT_COMMAND;
                continue;
            }

            size_t previous_response_len = s_slave_context.pending_response_len;

            spi_link_slave_prepare_response(s_slave_response_rx, request_len, "SEND_RESPONSE");
            phase = SPI_LINK_SLAVE_PHASE_SEND_RESPONSE;
            ESP_LOGD(SLAVE_TAG,
                     "phase resync: request arrived during SEND_RESPONSE, request_len=%u pending_response_len=%u",
                     (unsigned)request_len,
                     (unsigned)previous_response_len);
        }
    }
}

esp_err_t spi_link_slave_start(const spi_link_slave_config_t *config,
                               spi_link_slave_on_request_fn on_request,
                               void *context)
{
    spi_bus_config_t bus_config = {0};
    spi_slave_interface_config_t slave_config = {0};

    if (config == NULL || on_request == NULL || config->transfer_capacity == 0
            || config->transfer_capacity > SPI_LINK_MAX_TRANSFER_CAPACITY || config->command_length == 0
            || config->command_length > config->transfer_capacity) {
        return ESP_ERR_INVALID_ARG;
    }

    if (s_slave_context.started) {
        return ESP_ERR_INVALID_STATE;
    }

    s_slave_context = (spi_link_slave_context_t) {
        .started = true,
        .config = *config,
        .on_request = on_request,
        .context = context,
        .pending_response_len = 4U,
    };

    bus_config.mosi_io_num = config->mosi_io_num;
    bus_config.miso_io_num = config->miso_io_num;
    bus_config.sclk_io_num = config->sclk_io_num;
    bus_config.quadwp_io_num = config->quadwp_io_num;
    bus_config.quadhd_io_num = config->quadhd_io_num;
    bus_config.max_transfer_sz = config->transfer_capacity;

    slave_config.spics_io_num = config->cs_io_num;
    slave_config.flags = 0;
    slave_config.queue_size = 1;
    slave_config.mode = 0;
    slave_config.post_setup_cb = NULL;
    slave_config.post_trans_cb = NULL;

    esp_err_t ret = spi_slave_initialize(config->host_id, &bus_config, &slave_config, SPI_DMA_CH_AUTO);
    if (ret != ESP_OK) {
        s_slave_context.started = false;
        return ret;
    }

    if (xTaskCreateStatic(spi_link_slave_task,
                          config->task_name != NULL ? config->task_name : "spi_link_slave",
                          sizeof(s_slave_task_stack) / sizeof(StackType_t),
                          NULL,
                          config->task_priority > 0 ? config->task_priority : 5,
                          s_slave_task_stack,
                          &s_slave_task_buffer) == NULL) {
        s_slave_context.started = false;
        return ESP_FAIL;
    }

    ESP_LOGI(SLAVE_TAG, "SPI slave link ready host=%d sclk=%d mosi=%d miso=%d cs=%d",
             config->host_id,
             config->sclk_io_num,
             config->mosi_io_num,
             config->miso_io_num,
             config->cs_io_num);
    return ESP_OK;
}
