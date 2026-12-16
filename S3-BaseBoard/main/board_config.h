#pragma once

#include "driver/gpio.h"

// Shared SPI bus lines reserved on the S3 baseboard.
#define S3_SPI_SCLK_IO      GPIO_NUM_12
#define S3_SPI_MOSI_IO      GPIO_NUM_11
#define S3_SPI_MISO_IO      GPIO_NUM_13
#define S3_SPI_HD_IO        GPIO_NUM_9
#define S3_SPI_WP_IO        GPIO_NUM_14

// Four dedicated chip-select lines, one per C5 board.
#define S3_C5_CS0_IO        GPIO_NUM_10
#define S3_C5_CS1_IO        GPIO_NUM_3
#define S3_C5_CS2_IO        GPIO_NUM_8
#define S3_C5_CS3_IO        GPIO_NUM_18

// SD card interface reserved on the baseboard.
#define S3_SD_D2_IO         GPIO_NUM_2
#define S3_SD_D3_IO         GPIO_NUM_42
#define S3_SD_CMD_IO        GPIO_NUM_41
#define S3_SD_CLK_IO        GPIO_NUM_40
#define S3_SD_D0_IO         GPIO_NUM_39
#define S3_SD_D1_IO         GPIO_NUM_38

// Board management signals.
#define S3_VOUT_EN_IO       GPIO_NUM_45
#define S3_PD_ADC_IO        GPIO_NUM_7
#define S3_RESERVED_IO      GPIO_NUM_6

// UART0 host protocol fallback pins. The default PC-side control link is USB CDC.
#define S3_HOST_UART_TX_IO  GPIO_NUM_43
#define S3_HOST_UART_RX_IO  GPIO_NUM_44
#define S3_HOST_UART_BAUDRATE  (3 * 1000 * 1000)

// Shared I2C bus reserved for on-board management devices.
#define S3_I2C_SCL_IO       GPIO_NUM_47
#define S3_I2C_SDA_IO       GPIO_NUM_48
#define S3_I2C_FREQ_HZ      (100 * 1000)
#define S3_I2C_SCAN_ADDR_MIN 0x08
#define S3_I2C_SCAN_ADDR_MAX 0x77
#define S3_I2C_PROBE_TIMEOUT_MS 20
#define S3_I2C_GLITCH_IGNORE_CNT 7

// AD9508 clock distributor default board configuration.
#define S3_AD9508_I2C_ADDR          0x6C
#define S3_AD9508_RESET_IO          GPIO_NUM_NC
#define S3_AD9508_SYNC_IO           GPIO_NUM_NC
#define S3_AD9508_STARTUP_DELAY_MS  20
#define S3_AD9508_XFER_TIMEOUT_MS   50

#define S3_C5_DEVICE_COUNT  4

// Divider: 150k / 22k, Vin = Vadc * (150 + 22) / 22
#define S3_PD_DIVIDER_NUM   172
#define S3_PD_DIVIDER_DEN   22

static const gpio_num_t s3_c5_cs_pins[S3_C5_DEVICE_COUNT] = {
    S3_C5_CS0_IO,
    S3_C5_CS1_IO,
    S3_C5_CS2_IO,
    S3_C5_CS3_IO,
};
