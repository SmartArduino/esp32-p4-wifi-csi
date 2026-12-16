#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    AD9508_CHANNEL_0 = 0,
    AD9508_CHANNEL_1,
    AD9508_CHANNEL_2,
    AD9508_CHANNEL_3,
    AD9508_CHANNEL_COUNT,
} ad9508_channel_t;

typedef enum {
    AD9508_OUTPUT_PHASE_FORCE_HIGH = 0,
    AD9508_OUTPUT_PHASE_NORMAL = 1,
    AD9508_OUTPUT_PHASE_INVERTED = 2,
    AD9508_OUTPUT_PHASE_FORCE_LOW = 3,
} ad9508_output_phase_t;

typedef enum {
    AD9508_DIFF_OUT_MODE_LVDS_0P5X = 0,
    AD9508_DIFF_OUT_MODE_LVDS_0P75X = 1,
    AD9508_DIFF_OUT_MODE_LVDS_1X = 2,
    AD9508_DIFF_OUT_MODE_LVDS_1P25X = 3,
    AD9508_DIFF_OUT_MODE_HSTL_1X = 4,
    AD9508_DIFF_OUT_MODE_HSTL_BOOST = 5,
} ad9508_diff_out_mode_t;

typedef struct {
    bool enable_out_p;
    ad9508_output_phase_t out_p_phase;
    bool enable_out_n;
    ad9508_output_phase_t out_n_phase;
} ad9508_cmos_cfg_t;

typedef struct {
    i2c_master_bus_handle_t i2c_bus;
    i2c_master_dev_handle_t i2c_dev;
    uint8_t i2c_addr;
    uint32_t scl_speed_hz;
    int xfer_timeout_ms;
    gpio_num_t reset_gpio;
    gpio_num_t sync_gpio;
} ad9508_dev_t;

/**
 * @brief 初始化 AD9508 设备并将芯片恢复到默认状态。
 *
 * 调用方需要提供有效的 I2C 总线句柄以及 AD9508 的 7-bit 器件地址。
 * 若 `reset_gpio` 已连接，驱动会先执行硬件复位；否则仅等待芯片启动
 * 时序满足后，再完成探测与软复位流程。
 *
 * @param[in,out] dev AD9508 设备描述符
 *
 * @return
 *      - ESP_OK: 初始化成功
 *      - ESP_ERR_INVALID_ARG: 输入配置非法
 *      - ESP_ERR_NOT_FOUND: 器件存在响应，但型号不匹配
 *      - 其他: I2C 或 GPIO 操作失败
 */
esp_err_t ad9508_init(ad9508_dev_t *dev);

/**
 * @brief 从 I2C 总线上移除 AD9508 设备句柄。
 *
 * @param[in,out] dev AD9508 设备描述符
 *
 * @return
 *      - ESP_OK: 设备句柄已移除或本就不存在
 *      - ESP_ERR_INVALID_ARG: 设备描述符非法
 *      - 其他: I2C 移除设备失败
 */
esp_err_t ad9508_deinit(ad9508_dev_t *dev);

/**
 * @brief 读取 AD9508 的 Part ID 寄存器并校验器件身份。
 *
 * @param[in] dev AD9508 设备描述符
 *
 * @return
 *      - ESP_OK: Part ID 与 AD9508 一致
 *      - ESP_ERR_NOT_FOUND: 器件有响应，但型号不匹配
 *      - 其他: I2C 事务失败
 */
esp_err_t ad9508_probe(const ad9508_dev_t *dev);

/**
 * @brief 读取芯片修订版本寄存器。
 *
 * @param[in] dev AD9508 设备描述符
 * @param[out] revision 芯片修订版本值
 *
 * @return
 *      - ESP_OK: 读取成功
 *      - ESP_ERR_INVALID_ARG: 输入参数非法
 *      - 其他: I2C 事务失败
 */
esp_err_t ad9508_read_revision(const ad9508_dev_t *dev, uint8_t *revision);

/**
 * @brief 发送 I2C 模式软复位命令。
 *
 * @param[in] dev AD9508 设备描述符
 *
 * @return
 *      - ESP_OK: 软复位命令发送成功
 *      - 其他: I2C 事务失败
 */
esp_err_t ad9508_soft_reset(const ad9508_dev_t *dev);

/**
 * @brief 写入单个寄存器。
 *
 * @param[in] dev AD9508 设备描述符
 * @param[in] reg 16 位寄存器地址
 * @param[in] value 寄存器值
 *
 * @return
 *      - ESP_OK: 写入成功
 *      - 其他: I2C 事务失败
 */
esp_err_t ad9508_write_reg(const ad9508_dev_t *dev, uint16_t reg, uint8_t value);

/**
 * @brief 读取单个寄存器。
 *
 * @param[in] dev AD9508 设备描述符
 * @param[in] reg 16 位寄存器地址
 * @param[out] value 读取到的寄存器值
 *
 * @return
 *      - ESP_OK: 读取成功
 *      - ESP_ERR_INVALID_ARG: 输入参数非法
 *      - 其他: I2C 事务失败
 */
esp_err_t ad9508_read_reg(const ad9508_dev_t *dev, uint16_t reg, uint8_t *value);

/**
 * @brief 连续写入一段寄存器。
 *
 * @param[in] dev AD9508 设备描述符
 * @param[in] start_reg 起始 16 位寄存器地址
 * @param[in] data 写入数据缓冲区
 * @param[in] len 写入字节数
 *
 * @return
 *      - ESP_OK: 写入成功
 *      - ESP_ERR_INVALID_ARG: 输入参数非法
 *      - 其他: I2C 事务失败
 */
esp_err_t ad9508_write_regs(const ad9508_dev_t *dev, uint16_t start_reg, const uint8_t *data, size_t len);

/**
 * @brief 连续读取一段寄存器。
 *
 * @param[in] dev AD9508 设备描述符
 * @param[in] start_reg 起始 16 位寄存器地址
 * @param[out] data 读取目标缓冲区
 * @param[in] len 读取字节数
 *
 * @return
 *      - ESP_OK: 读取成功
 *      - ESP_ERR_INVALID_ARG: 输入参数非法
 *      - 其他: I2C 事务失败
 */
esp_err_t ad9508_read_regs(const ad9508_dev_t *dev, uint16_t start_reg, uint8_t *data, size_t len);

/**
 * @brief 配置指定输出通道的分频值。
 *
 * AD9508 寄存器中保存的是 `目标分频值 - 1`，而该接口直接接受更直观的
 * 实际分频值，并在内部完成换算。
 *
 * @param[in] dev AD9508 设备描述符
 * @param[in] ch 输出通道
 * @param[in] divider 分频值，范围 1..1024
 *
 * @return
 *      - ESP_OK: 分频配置成功
 *      - ESP_ERR_INVALID_ARG: 通道号或分频值非法
 *      - 其他: I2C 事务失败
 */
esp_err_t ad9508_set_divider(const ad9508_dev_t *dev, ad9508_channel_t ch, uint16_t divider);

/**
 * @brief 配置指定输出通道的相位偏移步数。
 *
 * 相位单位为半个输入周期步进。
 *
 * @param[in] dev AD9508 设备描述符
 * @param[in] ch 输出通道
 * @param[in] phase_steps 相位步数，范围 0..2047
 *
 * @return
 *      - ESP_OK: 相位配置成功
 *      - ESP_ERR_INVALID_ARG: 通道号或相位值非法
 *      - 其他: I2C 事务失败
 */
esp_err_t ad9508_set_phase_steps(const ad9508_dev_t *dev, ad9508_channel_t ch, uint16_t phase_steps);

/**
 * @brief 将指定通道配置为差分 LVDS/HSTL 输出。
 *
 * 该接口会保留通道的掉电位与同步屏蔽位，仅更新输出模式位，并清空
 * CMOS 控制寄存器，使该通道回到差分输出路径。
 *
 * @param[in] dev AD9508 设备描述符
 * @param[in] ch 输出通道
 * @param[in] mode 差分输出模式
 *
 * @return
 *      - ESP_OK: 输出模式配置成功
 *      - ESP_ERR_INVALID_ARG: 通道号或模式非法
 *      - 其他: I2C 事务失败
 */
esp_err_t ad9508_configure_diff_output(const ad9508_dev_t *dev,
                                       ad9508_channel_t ch,
                                       ad9508_diff_out_mode_t mode);

/**
 * @brief 将指定通道配置为 CMOS 输出。
 *
 * 驱动会先切换通道模式到 CMOS/高阻输出，再根据 `cfg` 写入 P/N 路的
 * 使能位与相位控制位。
 *
 * @param[in] dev AD9508 设备描述符
 * @param[in] ch 输出通道
 * @param[in] cfg CMOS 输出配置
 *
 * @return
 *      - ESP_OK: CMOS 输出配置成功
 *      - ESP_ERR_INVALID_ARG: 通道号或配置非法
 *      - 其他: I2C 事务失败
 */
esp_err_t ad9508_configure_cmos_output(const ad9508_dev_t *dev,
                                       ad9508_channel_t ch,
                                       const ad9508_cmos_cfg_t *cfg);

/**
 * @brief 控制指定通道是否进入掉电状态。
 *
 * @param[in] dev AD9508 设备描述符
 * @param[in] ch 输出通道
 * @param[in] enable `true` 表示进入掉电，`false` 表示保持工作
 *
 * @return
 *      - ESP_OK: 掉电位更新成功
 *      - ESP_ERR_INVALID_ARG: 通道号非法
 *      - 其他: I2C 事务失败
 */
esp_err_t ad9508_set_power_down(const ad9508_dev_t *dev, ad9508_channel_t ch, bool enable);

/**
 * @brief 控制指定通道是否参与同步事件。
 *
 * @param[in] dev AD9508 设备描述符
 * @param[in] ch 输出通道
 * @param[in] masked `true` 表示屏蔽同步，`false` 表示参与同步
 *
 * @return
 *      - ESP_OK: 同步屏蔽位更新成功
 *      - ESP_ERR_INVALID_ARG: 通道号非法
 *      - 其他: I2C 事务失败
 */
esp_err_t ad9508_set_sync_mask(const ad9508_dev_t *dev, ad9508_channel_t ch, bool masked);

/**
 * @brief 当 SYNC GPIO 已连接时，触发一次硬件同步脉冲。
 *
 * @param[in] dev AD9508 设备描述符
 *
 * @return
 *      - ESP_OK: 同步脉冲发送成功
 *      - ESP_ERR_NOT_SUPPORTED: 未配置 SYNC GPIO
 *      - 其他: GPIO 操作失败
 */
esp_err_t ad9508_sync_outputs(const ad9508_dev_t *dev);

#ifdef __cplusplus
}
#endif
