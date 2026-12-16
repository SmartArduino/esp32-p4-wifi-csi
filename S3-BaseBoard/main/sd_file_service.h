#pragma once
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define SD_FILE_LIST 0x20
#define SD_FILE_READ 0x21
#define SD_FILE_DELETE 0x22

/* Caller serializes against capture START and holds the storage file lock.
 * Card must be mounted, capture stopped and CSV closed. No formatting occurs. */
esp_err_t sd_file_service_request(uint8_t command, const uint8_t *request, size_t request_len,
                                 uint8_t *output, size_t capacity, size_t *output_len);
