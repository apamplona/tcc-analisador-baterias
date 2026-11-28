
#ifndef CSV_LOGGER_H
#define CSV_LOGGER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

esp_err_t csv_logger_init(void);

esp_err_t csv_logger_log(
    float voltage_v,
    float current_a,
    float current_reference_a,
    float temperature_c,
    float humidity_percent,
    bool temperature_valid,
    uint8_t dac_value,
    float vdac_v,
    float vref_v
);

esp_err_t csv_logger_flush(void);
esp_err_t csv_logger_close(void);

const char *csv_logger_get_path(void);

esp_err_t csv_logger_dump_to_console(void);

esp_err_t csv_logger_storage_info(
    size_t *total_bytes,
    size_t *used_bytes
);

esp_err_t csv_logger_print_storage_status(void);
esp_err_t csv_logger_list_files(void);
esp_err_t csv_logger_dump_number(unsigned int number);
esp_err_t csv_logger_delete_number(unsigned int number);

#endif
