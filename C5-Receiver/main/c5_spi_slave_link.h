#pragma once

#include <stdbool.h>

#include "esp_err.h"

esp_err_t c5_spi_slave_link_init(void);
bool c5_spi_slave_link_get_comm_status(void);
void c5_spi_slave_link_clear_comm_status(void);
