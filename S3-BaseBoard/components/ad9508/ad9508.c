#include "ad9508.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_check.h"
#include "esp_log.h"

#define AD9508_DEFAULT_SCL_SPEED_HZ    (400 * 1000)
#define AD9508_DEFAULT_TIMEOUT_MS      50
#define AD9508_STARTUP_DELAY_MS        20
#define AD9508_RESET_PULSE_MS          1
#define AD9508_SYNC_PULSE_MS           1

#define AD9508_REG_I2C_CONTROL         0x0000
#define AD9508_REG_REVISION            0x000A
#define AD9508_REG_PART_ID_LOW         0x000C
#define AD9508_REG_PART_ID_HIGH        0x000D
#define AD9508_REG_SYNC_BAR            0x0014

#define AD9508_REG_OUT0_BASE           0x0015
#define AD9508_REG_OUT_STRIDE          0x0006

#define AD9508_REG_OFFSET_DIV_LSB      0
#define AD9508_REG_OFFSET_DIV_MSB      1
#define AD9508_REG_OFFSET_PHASE_LSB    2
#define AD9508_REG_OFFSET_PHASE_MSB    3
#define AD9508_REG_OFFSET_DRIVER_CTRL  4
#define AD9508_REG_OFFSET_CMOS_CTRL    5

#define AD9508_EXPECTED_PART_ID_LOW    0x05
#define AD9508_EXPECTED_PART_ID_HIGH   0x00
#define AD9508_SOFT_RESET_VALUE        0x24

#define AD9508_DRIVER_CTRL_PD_MASK        0x80
#define AD9508_DRIVER_CTRL_SYNCMASK_MASK  0x40
#define AD9508_DRIVER_CTRL_PHASE_MASK     0x30
#define AD9508_DRIVER_CTRL_MODE_MASK      0x0E
#define AD9508_DRIVER_CTRL_PHASE_SHIFT    4
#define AD9508_DRIVER_CTRL_MODE_SHIFT     1

#define AD9508_CMOS_MODE_CODE          0x06
#define AD9508_CMOS_CTRL_OUT_P_EN      0x80
#define AD9508_CMOS_CTRL_OUT_N_EN      0x10
#define AD9508_CMOS_CTRL_OUT_P_SHIFT   5
#define AD9508_CMOS_CTRL_OUT_N_SHIFT   2

static const char *TAG = "ad9508";

/**
 * @brief 毫秒延时辅助函数。
 *
 * 为避免 `pdMS_TO_TICKS()` 在极小延时时得到 0，这里保证至少让出
 * 一个调度 tick，适合复位与启动等待这类对精度要求不高的场景。
 *
 * @param[in] delay_ms 延时时长，单位 ms
 */
static void ad9508_delay_ms(uint32_t delay_ms)
{
    TickType_t delay_ticks = pdMS_TO_TICKS(delay_ms);
    vTaskDelay(delay_ticks > 0 ? delay_ticks : 1);
}

/**
 * @brief 判断指定 GPIO 在当前板级配置中是否实际接线。
 *
 * @param[in] gpio 板级配置中的 GPIO 编号
 *
 * @return `true` 表示该引脚已连接，`false` 表示未连接
 */
static bool ad9508_gpio_is_connected(gpio_num_t gpio)
{
    return gpio >= 0 && gpio != GPIO_NUM_NC;
}

/**
 * @brief 校验 AD9508 描述符中的基础配置字段。
 *
 * @param[in] dev AD9508 设备描述符
 *
 * @return
 *      - ESP_OK: 描述符基础字段合法
 *      - ESP_ERR_INVALID_ARG: 描述符内容不完整或非法
 */
static esp_err_t ad9508_validate_descriptor(const ad9508_dev_t *dev)
{
    ESP_RETURN_ON_FALSE(dev != NULL, ESP_ERR_INVALID_ARG, TAG, "device descriptor is null");
    ESP_RETURN_ON_FALSE(dev->i2c_bus != NULL, ESP_ERR_INVALID_ARG, TAG, "i2c bus handle is null");
    ESP_RETURN_ON_FALSE(dev->i2c_addr <= 0x7F, ESP_ERR_INVALID_ARG, TAG, "invalid i2c addr=0x%02X", dev->i2c_addr);
    return ESP_OK;
}

/**
 * @brief 校验设备是否已经具备 I2C 访问条件。
 *
 * @param[in] dev AD9508 设备描述符
 *
 * @return
 *      - ESP_OK: 设备句柄可用于 I2C 事务
 *      - ESP_ERR_INVALID_STATE: 设备句柄尚未创建
 *      - 其他: 基础描述符校验失败
 */
static esp_err_t ad9508_validate_ready(const ad9508_dev_t *dev)
{
    ESP_RETURN_ON_ERROR(ad9508_validate_descriptor(dev), TAG, "invalid descriptor");
    ESP_RETURN_ON_FALSE(dev->i2c_dev != NULL, ESP_ERR_INVALID_STATE, TAG, "i2c device handle not ready");
    return ESP_OK;
}

/**
 * @brief 将逻辑通道号转换为对应的寄存器基地址。
 *
 * @param[in] ch 输出通道
 * @param[out] base_reg 通道寄存器基地址
 *
 * @return
 *      - ESP_OK: 通道号合法
 *      - ESP_ERR_INVALID_ARG: 通道号越界
 */
static esp_err_t ad9508_get_channel_base(ad9508_channel_t ch, uint16_t *base_reg)
{
    ESP_RETURN_ON_FALSE(base_reg != NULL, ESP_ERR_INVALID_ARG, TAG, "base_reg is null");
    ESP_RETURN_ON_FALSE(ch >= AD9508_CHANNEL_0 && ch < AD9508_CHANNEL_COUNT,
                        ESP_ERR_INVALID_ARG, TAG, "invalid channel=%d", (int)ch);

    *base_reg = AD9508_REG_OUT0_BASE + ((uint16_t)ch * AD9508_REG_OUT_STRIDE);
    return ESP_OK;
}

/**
 * @brief 初始化一个可选控制 GPIO，并设置默认输出电平。
 *
 * @param[in] gpio 待配置 GPIO
 * @param[in] level 配置完成后的默认电平
 *
 * @return
 *      - ESP_OK: GPIO 已配置完成，或该引脚本就未连接
 *      - 其他: GPIO 配置失败
 */
static esp_err_t ad9508_prepare_control_gpio(gpio_num_t gpio, int level)
{
    if (!ad9508_gpio_is_connected(gpio)) {
        return ESP_OK;
    }

    gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << gpio,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };

    ESP_RETURN_ON_ERROR(gpio_config(&cfg), TAG, "gpio_config failed for gpio=%d", gpio);
    ESP_RETURN_ON_ERROR(gpio_set_level(gpio, level), TAG, "gpio_set_level failed for gpio=%d", gpio);
    return ESP_OK;
}

/**
 * @brief 如有需要，将 AD9508 挂到共享 I2C 总线上。
 *
 * @param[in,out] dev AD9508 设备描述符
 *
 * @return
 *      - ESP_OK: 设备句柄已存在或创建成功
 *      - 其他: I2C 设备挂载失败
 */
static esp_err_t ad9508_ensure_i2c_device(ad9508_dev_t *dev)
{
    ESP_RETURN_ON_ERROR(ad9508_validate_descriptor(dev), TAG, "invalid descriptor");

    if (dev->i2c_dev != NULL) {
        return ESP_OK;
    }

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = dev->i2c_addr,
        .scl_speed_hz = dev->scl_speed_hz ? dev->scl_speed_hz : AD9508_DEFAULT_SCL_SPEED_HZ,
        .scl_wait_us = 0,
        .flags.disable_ack_check = false,
    };

    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(dev->i2c_bus, &dev_cfg, &dev->i2c_dev),
                        TAG, "i2c add device failed addr=0x%02X", dev->i2c_addr);
    return ESP_OK;
}

/**
 * @brief 当 RESET 引脚已连接时，执行一次硬件复位。
 *
 * @param[in] dev AD9508 设备描述符
 *
 * @return
 *      - ESP_OK: 复位完成或已跳过
 *      - 其他: GPIO 电平控制失败
 */
static esp_err_t ad9508_hard_reset_if_available(const ad9508_dev_t *dev)
{
    if (!ad9508_gpio_is_connected(dev->reset_gpio)) {
        return ESP_OK;
    }

    ESP_RETURN_ON_ERROR(gpio_set_level(dev->reset_gpio, 0), TAG,
                        "assert reset failed addr=0x%02X", dev->i2c_addr);
    ad9508_delay_ms(AD9508_RESET_PULSE_MS);
    ESP_RETURN_ON_ERROR(gpio_set_level(dev->reset_gpio, 1), TAG,
                        "release reset failed addr=0x%02X", dev->i2c_addr);
    ad9508_delay_ms(AD9508_STARTUP_DELAY_MS);
    return ESP_OK;
}

/**
 * @brief 按位更新指定通道 DRIVER_CTRL 寄存器中的局部字段。
 *
 * 该辅助函数遵循“先读回当前寄存器，再按 mask 修改，再写回”的流程，
 * 用于避免误覆盖同一寄存器中的其他控制位。
 *
 * @param[in] dev AD9508 设备描述符
 * @param[in] ch 输出通道
 * @param[in] clear_mask 写入前需要清除的位掩码
 * @param[in] set_bits 清位后需要设置的新位
 *
 * @return
 *      - ESP_OK: 寄存器字段更新成功
 *      - 其他: 通道换算或 I2C 事务失败
 */
static esp_err_t ad9508_update_driver_ctrl(const ad9508_dev_t *dev,
                                           ad9508_channel_t ch,
                                           uint8_t clear_mask,
                                           uint8_t set_bits)
{
    uint16_t base_reg = 0;
    uint8_t driver_ctrl = 0;

    ESP_RETURN_ON_ERROR(ad9508_get_channel_base(ch, &base_reg), TAG, "invalid channel");
    ESP_RETURN_ON_ERROR(ad9508_read_reg(dev, base_reg + AD9508_REG_OFFSET_DRIVER_CTRL, &driver_ctrl),
                        TAG, "read driver ctrl failed ch=%d", (int)ch);

    driver_ctrl = (driver_ctrl & (uint8_t)(~clear_mask)) | set_bits;

    ESP_RETURN_ON_ERROR(ad9508_write_reg(dev, base_reg + AD9508_REG_OFFSET_DRIVER_CTRL, driver_ctrl),
                        TAG, "write driver ctrl failed ch=%d", (int)ch);
    return ESP_OK;
}

/**
 * @brief 执行 AD9508 上电后的探测与复位序列。
 *
 * 初始化顺序为：等待启动时序满足，探测器件身份，读取修订版本，
 * 然后发送软复位并再次探测。这样可以在尽量早的阶段确认目标地址
 * 上确实是 AD9508，并在驱动正式使用前回到可预期的默认状态。
 *
 * @param[in] dev AD9508 设备描述符
 *
 * @return
 *      - ESP_OK: 启动序列执行成功
 *      - 其他: 任一步骤失败
 */
static esp_err_t ad9508_run_startup_sequence(const ad9508_dev_t *dev)
{
    uint8_t revision = 0;
    esp_err_t ret = ESP_OK;

    if (ad9508_gpio_is_connected(dev->reset_gpio)) {
        ESP_RETURN_ON_ERROR(ad9508_hard_reset_if_available(dev), TAG, "hardware reset failed");
    } else {
        ad9508_delay_ms(AD9508_STARTUP_DELAY_MS);
    }

    ESP_RETURN_ON_ERROR(ad9508_probe(dev), TAG, "probe failed addr=0x%02X", dev->i2c_addr);

    ret = ad9508_read_revision(dev, &revision);
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "AD9508 detected addr=0x%02X revision=0x%02X", dev->i2c_addr, revision);
    } else {
        ESP_LOGW(TAG, "revision read failed addr=0x%02X: %s", dev->i2c_addr, esp_err_to_name(ret));
    }

    ESP_RETURN_ON_ERROR(ad9508_soft_reset(dev), TAG, "soft reset failed addr=0x%02X", dev->i2c_addr);
    ad9508_delay_ms(AD9508_STARTUP_DELAY_MS);
    ESP_RETURN_ON_ERROR(ad9508_probe(dev), TAG, "probe after reset failed addr=0x%02X", dev->i2c_addr);
    return ESP_OK;
}

esp_err_t ad9508_deinit(ad9508_dev_t *dev)
{
    ESP_RETURN_ON_ERROR(ad9508_validate_descriptor(dev), TAG, "invalid descriptor");

    if (dev->i2c_dev == NULL) {
        return ESP_OK;
    }

    ESP_RETURN_ON_ERROR(i2c_master_bus_rm_device(dev->i2c_dev), TAG,
                        "remove i2c device failed addr=0x%02X", dev->i2c_addr);
    dev->i2c_dev = NULL;
    return ESP_OK;
}

esp_err_t ad9508_write_regs(const ad9508_dev_t *dev, uint16_t start_reg, const uint8_t *data, size_t len)
{
    uint8_t reg_addr[2] = {
        (uint8_t)(start_reg >> 8),
        (uint8_t)(start_reg & 0xFF),
    };
    i2c_master_transmit_multi_buffer_info_t tx_buffers[2] = {
        {
            .write_buffer = reg_addr,
            .buffer_size = sizeof(reg_addr),
        },
        {
            .write_buffer = data,
            .buffer_size = len,
        },
    };

    ESP_RETURN_ON_ERROR(ad9508_validate_ready(dev), TAG, "device not ready");
    ESP_RETURN_ON_FALSE(data != NULL && len > 0, ESP_ERR_INVALID_ARG, TAG, "invalid write buffer");

    ESP_RETURN_ON_ERROR(i2c_master_multi_buffer_transmit(dev->i2c_dev,
                                                         tx_buffers,
                                                         sizeof(tx_buffers) / sizeof(tx_buffers[0]),
                                                         dev->xfer_timeout_ms > 0 ? dev->xfer_timeout_ms : AD9508_DEFAULT_TIMEOUT_MS),
                        TAG, "write regs failed addr=0x%02X reg=0x%04X len=%u",
                        dev->i2c_addr, start_reg, (unsigned)len);
    return ESP_OK;
}

esp_err_t ad9508_read_regs(const ad9508_dev_t *dev, uint16_t start_reg, uint8_t *data, size_t len)
{
    uint8_t reg_addr[2] = {
        (uint8_t)(start_reg >> 8),
        (uint8_t)(start_reg & 0xFF),
    };

    ESP_RETURN_ON_ERROR(ad9508_validate_ready(dev), TAG, "device not ready");
    ESP_RETURN_ON_FALSE(data != NULL && len > 0, ESP_ERR_INVALID_ARG, TAG, "invalid read buffer");

    ESP_RETURN_ON_ERROR(i2c_master_transmit_receive(dev->i2c_dev,
                                                    reg_addr,
                                                    sizeof(reg_addr),
                                                    data,
                                                    len,
                                                    dev->xfer_timeout_ms > 0 ? dev->xfer_timeout_ms : AD9508_DEFAULT_TIMEOUT_MS),
                        TAG, "read regs failed addr=0x%02X reg=0x%04X len=%u",
                        dev->i2c_addr, start_reg, (unsigned)len);
    return ESP_OK;
}

esp_err_t ad9508_write_reg(const ad9508_dev_t *dev, uint16_t reg, uint8_t value)
{
    return ad9508_write_regs(dev, reg, &value, 1);
}

esp_err_t ad9508_read_reg(const ad9508_dev_t *dev, uint16_t reg, uint8_t *value)
{
    ESP_RETURN_ON_FALSE(value != NULL, ESP_ERR_INVALID_ARG, TAG, "value is null");
    return ad9508_read_regs(dev, reg, value, 1);
}

esp_err_t ad9508_probe(const ad9508_dev_t *dev)
{
    uint8_t part_id[2] = {0};

    ESP_RETURN_ON_ERROR(ad9508_read_regs(dev, AD9508_REG_PART_ID_LOW, part_id, sizeof(part_id)),
                        TAG, "part id read failed addr=0x%02X", dev->i2c_addr);

    if (part_id[0] != AD9508_EXPECTED_PART_ID_LOW || part_id[1] != AD9508_EXPECTED_PART_ID_HIGH) {
        ESP_LOGE(TAG,
                 "unexpected part id addr=0x%02X low=0x%02X high=0x%02X expected=0x%02X%02X",
                 dev->i2c_addr,
                 part_id[0],
                 part_id[1],
                 AD9508_EXPECTED_PART_ID_HIGH,
                 AD9508_EXPECTED_PART_ID_LOW);
        return ESP_ERR_NOT_FOUND;
    }

    return ESP_OK;
}

esp_err_t ad9508_read_revision(const ad9508_dev_t *dev, uint8_t *revision)
{
    ESP_RETURN_ON_FALSE(revision != NULL, ESP_ERR_INVALID_ARG, TAG, "revision is null");
    return ad9508_read_reg(dev, AD9508_REG_REVISION, revision);
}

esp_err_t ad9508_soft_reset(const ad9508_dev_t *dev)
{
    ESP_RETURN_ON_ERROR(ad9508_write_reg(dev, AD9508_REG_I2C_CONTROL, AD9508_SOFT_RESET_VALUE),
                        TAG, "soft reset failed addr=0x%02X", dev->i2c_addr);
    return ESP_OK;
}

esp_err_t ad9508_init(ad9508_dev_t *dev)
{
    bool device_added = false;
    esp_err_t ret = ESP_OK;

    ESP_RETURN_ON_ERROR(ad9508_validate_descriptor(dev), TAG, "invalid descriptor");

    ESP_RETURN_ON_ERROR(ad9508_prepare_control_gpio(dev->reset_gpio, 1), TAG, "reset gpio init failed");
    ESP_RETURN_ON_ERROR(ad9508_prepare_control_gpio(dev->sync_gpio, 1), TAG, "sync gpio init failed");

    if (dev->i2c_dev == NULL) {
        ESP_RETURN_ON_ERROR(ad9508_ensure_i2c_device(dev), TAG, "create i2c device failed");
        device_added = true;
    }

    ESP_GOTO_ON_ERROR(ad9508_run_startup_sequence(dev), err, TAG, "startup sequence failed addr=0x%02X", dev->i2c_addr);

    ESP_LOGI(TAG, "AD9508 initialized addr=0x%02X sync_gpio=%d reset_gpio=%d",
             dev->i2c_addr, dev->sync_gpio, dev->reset_gpio);
    return ESP_OK;

err:
    if (device_added) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(ad9508_deinit(dev));
    }
    return ret;
}

esp_err_t ad9508_set_divider(const ad9508_dev_t *dev, ad9508_channel_t ch, uint16_t divider)
{
    uint16_t base_reg = 0;
    uint16_t reg_div = 0;
    uint8_t div_regs[2] = {0};

    ESP_RETURN_ON_FALSE(divider >= 1 && divider <= 1024,
                        ESP_ERR_INVALID_ARG, TAG, "invalid divider=%u", divider);
    ESP_RETURN_ON_ERROR(ad9508_get_channel_base(ch, &base_reg), TAG, "invalid channel");

    reg_div = divider - 1;
    div_regs[AD9508_REG_OFFSET_DIV_LSB] = (uint8_t)(reg_div & 0xFF);
    div_regs[AD9508_REG_OFFSET_DIV_MSB] = (uint8_t)((reg_div >> 8) & 0x03);

    ESP_RETURN_ON_ERROR(ad9508_write_regs(dev, base_reg + AD9508_REG_OFFSET_DIV_LSB, div_regs, sizeof(div_regs)),
                        TAG, "set divider failed addr=0x%02X ch=%d divider=%u",
                        dev->i2c_addr, (int)ch, divider);
    return ESP_OK;
}

esp_err_t ad9508_set_phase_steps(const ad9508_dev_t *dev, ad9508_channel_t ch, uint16_t phase_steps)
{
    uint16_t base_reg = 0;
    uint8_t phase_regs[2] = {0};

    ESP_RETURN_ON_FALSE(phase_steps <= 2047,
                        ESP_ERR_INVALID_ARG, TAG, "invalid phase_steps=%u", phase_steps);
    ESP_RETURN_ON_ERROR(ad9508_get_channel_base(ch, &base_reg), TAG, "invalid channel");

    phase_regs[0] = (uint8_t)(phase_steps & 0xFF);
    phase_regs[1] = (uint8_t)((phase_steps >> 8) & 0x07);

    ESP_RETURN_ON_ERROR(ad9508_write_regs(dev, base_reg + AD9508_REG_OFFSET_PHASE_LSB, phase_regs, sizeof(phase_regs)),
                        TAG, "set phase failed addr=0x%02X ch=%d phase=%u",
                        dev->i2c_addr, (int)ch, phase_steps);
    return ESP_OK;
}

esp_err_t ad9508_configure_diff_output(const ad9508_dev_t *dev,
                                       ad9508_channel_t ch,
                                       ad9508_diff_out_mode_t mode)
{
    uint16_t base_reg = 0;
    uint8_t mode_bits = (uint8_t)(((uint8_t)mode << AD9508_DRIVER_CTRL_MODE_SHIFT) & AD9508_DRIVER_CTRL_MODE_MASK);

    ESP_RETURN_ON_FALSE(mode <= AD9508_DIFF_OUT_MODE_HSTL_BOOST,
                        ESP_ERR_INVALID_ARG, TAG, "invalid diff mode=%d", (int)mode);
    ESP_RETURN_ON_ERROR(ad9508_get_channel_base(ch, &base_reg), TAG, "invalid channel");

    ESP_RETURN_ON_ERROR(ad9508_update_driver_ctrl(dev, ch, AD9508_DRIVER_CTRL_MODE_MASK, mode_bits),
                        TAG, "configure diff output failed ch=%d", (int)ch);
    ESP_RETURN_ON_ERROR(ad9508_write_reg(dev, base_reg + AD9508_REG_OFFSET_CMOS_CTRL, 0x00),
                        TAG, "clear cmos ctrl failed ch=%d", (int)ch);
    return ESP_OK;
}

esp_err_t ad9508_configure_cmos_output(const ad9508_dev_t *dev,
                                       ad9508_channel_t ch,
                                       const ad9508_cmos_cfg_t *cfg)
{
    uint16_t base_reg = 0;
    uint8_t cmos_ctrl = 0;
    uint8_t mode_bits = (uint8_t)(AD9508_CMOS_MODE_CODE << AD9508_DRIVER_CTRL_MODE_SHIFT);

    ESP_RETURN_ON_FALSE(cfg != NULL, ESP_ERR_INVALID_ARG, TAG, "cfg is null");
    ESP_RETURN_ON_FALSE(cfg->out_p_phase <= AD9508_OUTPUT_PHASE_FORCE_LOW &&
                        cfg->out_n_phase <= AD9508_OUTPUT_PHASE_FORCE_LOW,
                        ESP_ERR_INVALID_ARG, TAG, "invalid cmos phase");
    ESP_RETURN_ON_ERROR(ad9508_get_channel_base(ch, &base_reg), TAG, "invalid channel");

    if (cfg->enable_out_p) {
        cmos_ctrl |= AD9508_CMOS_CTRL_OUT_P_EN;
    }
    if (cfg->enable_out_n) {
        cmos_ctrl |= AD9508_CMOS_CTRL_OUT_N_EN;
    }

    cmos_ctrl |= (uint8_t)(((uint8_t)cfg->out_p_phase & 0x03) << AD9508_CMOS_CTRL_OUT_P_SHIFT);
    cmos_ctrl |= (uint8_t)(((uint8_t)cfg->out_n_phase & 0x03) << AD9508_CMOS_CTRL_OUT_N_SHIFT);

    ESP_RETURN_ON_ERROR(ad9508_update_driver_ctrl(dev, ch, AD9508_DRIVER_CTRL_MODE_MASK, mode_bits),
                        TAG, "set cmos mode failed ch=%d", (int)ch);
    ESP_RETURN_ON_ERROR(ad9508_write_reg(dev, base_reg + AD9508_REG_OFFSET_CMOS_CTRL, cmos_ctrl),
                        TAG, "write cmos ctrl failed ch=%d", (int)ch);
    return ESP_OK;
}

esp_err_t ad9508_set_power_down(const ad9508_dev_t *dev, ad9508_channel_t ch, bool enable)
{
    return ad9508_update_driver_ctrl(dev,
                                     ch,
                                     AD9508_DRIVER_CTRL_PD_MASK,
                                     enable ? AD9508_DRIVER_CTRL_PD_MASK : 0);
}

esp_err_t ad9508_set_sync_mask(const ad9508_dev_t *dev, ad9508_channel_t ch, bool masked)
{
    return ad9508_update_driver_ctrl(dev,
                                     ch,
                                     AD9508_DRIVER_CTRL_SYNCMASK_MASK,
                                     masked ? AD9508_DRIVER_CTRL_SYNCMASK_MASK : 0);
}

esp_err_t ad9508_sync_outputs(const ad9508_dev_t *dev)
{
    ESP_RETURN_ON_ERROR(ad9508_validate_descriptor(dev), TAG, "invalid descriptor");
    ESP_RETURN_ON_FALSE(ad9508_gpio_is_connected(dev->sync_gpio),
                        ESP_ERR_NOT_SUPPORTED, TAG, "sync gpio is not connected");

    ESP_RETURN_ON_ERROR(gpio_set_level(dev->sync_gpio, 0), TAG,
                        "assert sync failed addr=0x%02X", dev->i2c_addr);
    ad9508_delay_ms(AD9508_SYNC_PULSE_MS);
    ESP_RETURN_ON_ERROR(gpio_set_level(dev->sync_gpio, 1), TAG,
                        "release sync failed addr=0x%02X", dev->i2c_addr);
    return ESP_OK;
}
