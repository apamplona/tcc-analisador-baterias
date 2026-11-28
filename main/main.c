
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_adc/adc_oneshot.h"

#include "voltage.h"
#include "current_baterry.h"
#include "current_control.h"
#include "temperature_sensor.h"
#include "csv_logger.h"
#include "serial_export.h"

#define BATTERY_CUTOFF_V             9.60f
#define LOW_VOLTAGE_CONFIRM_COUNT    5
#define CURRENT_PROFILE_STEP_SECONDS 30.0
#define CONTROL_PERIOD_MS            100
#define DATA_LOG_DIVIDER             5
#define TEMPERATURE_READ_DIVIDER     25

static const float CURRENT_PROFILE_A[] = {
    1.0f, 2.0f, 3.0f, 3.0f, 2.0f, 1.0f
};

#define CURRENT_PROFILE_LENGTH \
    (sizeof(CURRENT_PROFILE_A) / sizeof(CURRENT_PROFILE_A[0]))

/* Chamado somente depois de inicializar o controle do DAC. */
static void maintenance_mode(const char *reason, esp_err_t error)
{
    current_control_stop();

    if (error == ESP_OK) {
        ESP_LOGI("APP", "Ensaio encerrado: %s", reason);
    } else {
        ESP_LOGE("APP", "Ensaio interrompido: %s (%s)",
                 reason, esp_err_to_name(error));
    }

    esp_err_t close_ret = csv_logger_close();

    if (close_ret != ESP_OK) {
        ESP_LOGE("APP", "Falha ao fechar CSV: %s",
                 esp_err_to_name(close_ret));
    }

    ESP_LOGW("APP", "DAC zerado. Modo de manutencao ativo.");

    (void)serial_export_init();

    while (true) {
        serial_export_poll();
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

void app_main(void)
{
    voltage_init();

    adc_oneshot_unit_handle_t adc_handle =
        voltage_get_adc_handle();

    ESP_ERROR_CHECK(current_baterry_init(adc_handle));
    //ESP_ERROR_CHECK(temperature_sensor_init());
    ESP_ERROR_CHECK(current_control_init());

    /* Nao iniciar descarga sem CSV gravavel. */
    esp_err_t ret = csv_logger_init();

    if (ret != ESP_OK) {
        maintenance_mode(
            "Nao foi possivel iniciar o CSV", ret
        );
    }

    /* Verifica a bateria antes de aplicar corrente. */
    float initial_voltage = voltage_read();

    if (!isfinite(initial_voltage) ||
        initial_voltage <= BATTERY_CUTOFF_V) {

        maintenance_mode(
            "Tensao inicial ausente, invalida ou abaixo do corte",
            ESP_FAIL
        );
    }

    printf("\nArquivo CSV: %s\n", csv_logger_get_path());

    current_control_set_target(CURRENT_PROFILE_A[0]);

    int64_t test_start_time_us = esp_timer_get_time();

    printf(
        "\n========================================\n"
        "ENSAIO INICIADO\n"
        "Perfil: 1 -> 2 -> 3 -> 3 -> 2 -> 1 A\n"
        "Tempo por patamar: %.0f s\n"
        "Tensao de corte: %.2f V\n"
        "========================================\n\n",
        CURRENT_PROFILE_STEP_SECONDS,
        BATTERY_CUTOFF_V
    );

    float temperature_c = 0.0f;
    float humidity_percent = 0.0f;
    bool temperature_valid = false;

    int data_log_counter = 0;
    int temperature_counter = 0;
    int low_voltage_counter = 0;
    int last_profile_index = 0;

    while (true) {

        int64_t now_us = esp_timer_get_time();

        double elapsed_seconds =
            (now_us - test_start_time_us) / 1000000.0;

        float vbat = voltage_read();

        if (!isfinite(vbat) || vbat <= 0.0f) {
            maintenance_mode(
                "Leitura de tensao invalida",
                ESP_FAIL
            );
        }

        if (vbat <= BATTERY_CUTOFF_V) {
            low_voltage_counter++;
        } else {
            low_voltage_counter = 0;
        }

        if (low_voltage_counter >= LOW_VOLTAGE_CONFIRM_COUNT) {

            current_control_stop();

            printf(
                "\nFIM DO ENSAIO: tensao minima atingida. "
                "Vbat=%.3f V, limite=%.3f V, tempo=%.2f s\n",
                vbat,
                BATTERY_CUTOFF_V,
                elapsed_seconds
            );

            esp_err_t close_ret = csv_logger_close();

            if (close_ret != ESP_OK) {
                ESP_LOGE(
                    "APP",
                    "Erro ao finalizar CSV: %s",
                    esp_err_to_name(close_ret)
                );
            }

            esp_err_t dump_ret =
                csv_logger_dump_to_console();

            if (dump_ret != ESP_OK) {
                ESP_LOGE(
                    "APP",
                    "Falha na exportacao automatica: %s",
                    esp_err_to_name(dump_ret)
                );
            }

            maintenance_mode(
                "Fim normal por tensao de corte",
                ESP_OK
            );
        }

        int profile_index =
            (int)(elapsed_seconds / CURRENT_PROFILE_STEP_SECONDS)
            % (int)CURRENT_PROFILE_LENGTH;

        if (profile_index != last_profile_index) {

            last_profile_index = profile_index;

            current_control_set_target(
                CURRENT_PROFILE_A[profile_index]
            );

            printf(
                "Mudanca de carga: Iref=%.1f A | t=%.1f s\n",
                CURRENT_PROFILE_A[profile_index],
                elapsed_seconds
            );
        }

        float ibat = 0.0f;

        esp_err_t current_ret =
            current_baterry_read(&ibat);

        if (current_ret != ESP_OK || !isfinite(ibat)) {

            maintenance_mode(
                "Leitura de corrente invalida",
                current_ret == ESP_OK ? ESP_FAIL : current_ret
            );
        }

        current_control_update(ibat);
        /*
        temperature_counter++;

        if (temperature_counter >= TEMPERATURE_READ_DIVIDER) {

            temperature_counter = 0;  
            if (temperature_sensor_read(
                    &temperature_c,
                    &humidity_percent
                ) == ESP_OK) {

                temperature_valid = true;
            }
            
        }
        */
        data_log_counter++;

        if (data_log_counter >= DATA_LOG_DIVIDER) {

            data_log_counter = 0;

            float iref = current_control_get_target();
            uint8_t dac_value = current_control_get_dac();

            float vdac_est =
                current_control_get_vdac_estimate();

            float vref_est =
                current_control_get_vref_estimate();

            esp_err_t log_ret = csv_logger_log(
                vbat,
                ibat,
                iref,
                temperature_c,
                humidity_percent,
                temperature_valid,
                dac_value,
                vdac_est,
                vref_est
            );

            if (log_ret != ESP_OK) {
                maintenance_mode(
                    "Falha na gravacao ou SPIFFS cheio",
                    log_ret
                );
            }

            if (temperature_valid) {

                printf(
                    "t=%.1f s | Vbat=%.3f V | "
                    "Ibat=%.3f A | Iref=%.3f A | "
                    "Temp=%.1f C | UR=%.1f %% | "
                    "DAC=%u | Vdac~=%.3f V | "
                    "Vref~=%.3f V\n",

                    elapsed_seconds,
                    vbat,
                    ibat,
                    iref,
                    temperature_c,
                    humidity_percent,
                    (unsigned int)dac_value,
                    vdac_est,
                    vref_est
                );

            } else {

                printf(
                    "t=%.1f s | Vbat=%.3f V | "
                    "Ibat=%.3f A | Iref=%.3f A | "
                    "Temp=--- | UR=--- | "
                    "DAC=%u | Vdac~=%.3f V | "
                    "Vref~=%.3f V\n",

                    elapsed_seconds,
                    vbat,
                    ibat,
                    iref,
                    (unsigned int)dac_value,
                    vdac_est,
                    vref_est
                );
            }
        }

        vTaskDelay(pdMS_TO_TICKS(CONTROL_PERIOD_MS));
    }
}