#include "voltage.h"

#include <stdbool.h>

#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"

#include "esp_err.h"
#include "esp_log.h"

#define ADC_UNIT      ADC_UNIT_1
#define ADC_CHANNEL   ADC_CHANNEL_6
#define ADC_ATTEN     ADC_ATTEN_DB_12
#define ADC_BITWIDTH  ADC_BITWIDTH_DEFAULT

#define NUM_SAMPLES   64

#define R1            68000.0f
#define R2            12000.0f

#define DIVIDER_GAIN  ((R1 + R2) / R2)

static const char *TAG = "BATTERY_VOLTAGE";

static adc_oneshot_unit_handle_t adc_handle;
static adc_cali_handle_t cali_handle = NULL;

static bool calibration_enabled = false;

void voltage_init(void)
{
    adc_oneshot_unit_init_cfg_t cfg = {
        .unit_id = ADC_UNIT
    };

    ESP_ERROR_CHECK(
        adc_oneshot_new_unit(&cfg, &adc_handle)
    );

    adc_oneshot_chan_cfg_t chan_cfg = {
        .atten = ADC_ATTEN,
        .bitwidth = ADC_BITWIDTH
    };

    ESP_ERROR_CHECK(
        adc_oneshot_config_channel(
            adc_handle,
            ADC_CHANNEL,
            &chan_cfg
        )
    );

    adc_cali_line_fitting_config_t cali_cfg = {
        .unit_id = ADC_UNIT,
        .atten = ADC_ATTEN,
        .bitwidth = ADC_BITWIDTH
    };

    esp_err_t ret =
        adc_cali_create_scheme_line_fitting(
            &cali_cfg,
            &cali_handle
        );

    calibration_enabled = (ret == ESP_OK);

    if (calibration_enabled) {
        ESP_LOGI(
            TAG,
            "Calibracao ADC habilitada"
        );
    } else {
        ESP_LOGW(
            TAG,
            "Calibracao ADC indisponivel"
        );
    }

    ESP_LOGI(
        TAG,
        "GPIO34 configurado para leitura da bateria"
    );
}

float voltage_read(void)
{
    int raw_sum = 0;

    for (int k = 0; k < NUM_SAMPLES; k++) {

        int raw = 0;

        esp_err_t ret = adc_oneshot_read(
            adc_handle,
            ADC_CHANNEL,
            &raw
        );

        if (ret != ESP_OK) {
            ESP_LOGE(
                TAG,
                "Falha ao ler ADC: %s",
                esp_err_to_name(ret)
            );

            return -1.0f;
        }

        raw_sum += raw;
    }

    if (!calibration_enabled) {
        return -1.0f;
    }

    int voltage_mv = 0;

    esp_err_t ret = adc_cali_raw_to_voltage(
        cali_handle,
        raw_sum / NUM_SAMPLES,
        &voltage_mv
    );

    if (ret != ESP_OK) {
        ESP_LOGE(
            TAG,
            "Falha na conversao ADC: %s",
            esp_err_to_name(ret)
        );

        return -1.0f;
    }

    float vadc = voltage_mv / 1000.0f;

    return vadc * DIVIDER_GAIN;
}

adc_oneshot_unit_handle_t voltage_get_adc_handle(void)
{
    return adc_handle;
}
