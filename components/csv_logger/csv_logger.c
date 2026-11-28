#include "csv_logger.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_log.h"
#include "esp_spiffs.h"
#include "esp_timer.h"

#ifndef CSV_BASE_PATH
#define CSV_BASE_PATH         "/spiffs"
#endif

#ifndef CSV_PARTITION_LABEL
#define CSV_PARTITION_LABEL   "storage"
#endif

#define CSV_MAX_FILES         999U
#define CSV_FLUSH_INTERVAL    10U
#define CSV_SAFE_USED_PERCENT 75U

static const char *TAG = "CSV_LOGGER";

static FILE *s_file = NULL;
static bool s_mounted = false;

static char s_file_path[64] = {0};
static char s_file_buffer[2048];

static int64_t s_start_us = 0;
static int64_t s_last_us = 0;

static float s_last_current = 0.0f;
static float s_last_power = 0.0f;
static bool s_has_last = false;

static double s_charge_ah = 0.0;
static double s_energy_wh = 0.0;

static unsigned int s_records = 0;

static void num(
    char *dest,
    size_t len,
    double value,
    int decimals
)
{
    char fmt[16];

    snprintf(fmt, sizeof(fmt), "%%.%df", decimals);
    snprintf(dest, len, fmt, value);

    for (char *p = dest; *p; ++p) {
        if (*p == '.') {
            *p = ',';
        }
    }
}

static esp_err_t mount_storage(void)
{
    if (s_mounted) {
        return ESP_OK;
    }

    esp_vfs_spiffs_conf_t cfg = {
        .base_path = CSV_BASE_PATH,
        .partition_label = CSV_PARTITION_LABEL,
        .max_files = 5,
        .format_if_mount_failed = false
    };

    esp_err_t ret = esp_vfs_spiffs_register(&cfg);

    if (ret != ESP_OK) {
        ESP_LOGE(
            TAG,
            "Nao montou SPIFFS: %s (sem formatacao)",
            esp_err_to_name(ret)
        );
        return ret;
    }

    s_mounted = true;
    return ESP_OK;
}

esp_err_t csv_logger_storage_info(
    size_t *total,
    size_t *used
)
{
    if (!s_mounted) {
        return ESP_ERR_INVALID_STATE;
    }

    if (!total || !used) {
        return ESP_ERR_INVALID_ARG;
    }

    return esp_spiffs_info(
        CSV_PARTITION_LABEL,
        total,
        used
    );
}

esp_err_t csv_logger_print_storage_status(void)
{
    size_t total = 0;
    size_t used = 0;

    esp_err_t ret = csv_logger_storage_info(
        &total,
        &used
    );

    if (ret != ESP_OK) {
        return ret;
    }

    unsigned int pct = total
        ? (unsigned int)(100ULL * used / total)
        : 100U;

    ESP_LOGI(
        TAG,
        "SPIFFS: total=%u, usado=%u, livre=%u (%u%%)",
        (unsigned int)total,
        (unsigned int)used,
        (unsigned int)((total >= used) ? total - used : 0),
        pct
    );

    return ESP_OK;
}

static esp_err_t check_free_space(void)
{
    size_t total = 0;
    size_t used = 0;

    esp_err_t ret = csv_logger_storage_info(
        &total,
        &used
    );

    if (ret != ESP_OK) {
        return ret;
    }

    if (
        total == 0 ||
        100ULL * used >=
            (uint64_t)CSV_SAFE_USED_PERCENT * total
    ) {
        ESP_LOGE(
            TAG,
            "SPIFFS acima do limite de %u%% (%u/%u bytes)",
            CSV_SAFE_USED_PERCENT,
            (unsigned int)used,
            (unsigned int)total
        );

        return ESP_ERR_NO_MEM;
    }

    return ESP_OK;
}

static esp_err_t path_from_number(
    unsigned int number,
    char *out,
    size_t out_len
)
{
    if (number == 0 || number > CSV_MAX_FILES) {
        return ESP_ERR_INVALID_ARG;
    }

    int n = snprintf(
        out,
        out_len,
        CSV_BASE_PATH "/ensaio_%03u.csv",
        number
    );

    return (
        n < 0 || (size_t)n >= out_len
    ) ? ESP_ERR_INVALID_SIZE : ESP_OK;
}

static esp_err_t choose_filename(void)
{
    struct stat info;

    for (unsigned int i = 1; i <= CSV_MAX_FILES; i++) {

        esp_err_t ret = path_from_number(
            i,
            s_file_path,
            sizeof(s_file_path)
        );

        if (ret != ESP_OK) {
            return ret;
        }

        errno = 0;

        if (stat(s_file_path, &info) == 0) {
            continue;
        }

        if (errno == ENOENT) {
            return ESP_OK;
        }

        ESP_LOGE(
            TAG,
            "stat(%s): errno=%d (%s)",
            s_file_path,
            errno,
            strerror(errno)
        );

        return ESP_FAIL;
    }

    return ESP_ERR_NO_MEM;
}

esp_err_t csv_logger_init(void)
{
    if (s_file) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t ret = mount_storage();

    if (ret != ESP_OK) {
        return ret;
    }

    (void)csv_logger_print_storage_status();

    ret = check_free_space();

    if (ret != ESP_OK) {
        return ret;
    }

    ret = choose_filename();

    if (ret != ESP_OK) {
        return ret;
    }

    errno = 0;

    s_file = fopen(s_file_path, "w");

    if (!s_file) {
        ESP_LOGE(
            TAG,
            "fopen(%s): errno=%d (%s)",
            s_file_path,
            errno,
            strerror(errno)
        );

        return ESP_FAIL;
    }

    if (
        setvbuf(
            s_file,
            s_file_buffer,
            _IOFBF,
            sizeof(s_file_buffer)
        ) != 0
    ) {
        ESP_LOGE(
            TAG,
            "Falha ao configurar buffer do CSV"
        );

        (void)fclose(s_file);
        s_file = NULL;

        return ESP_FAIL;
    }

    int n = fprintf(
        s_file,
        "tempo_s;tensao_bateria_V;corrente_A;"
        "corrente_ref_A;potencia_W;"
        "temperatura_C;umidade_pct;DAC;"
        "Vdac_V;Vref_V;carga_Ah;energia_Wh\n"
    );

    if (n < 0 || fflush(s_file) != 0) {
        ESP_LOGE(
            TAG,
            "Falha no cabecalho CSV: errno=%d (%s)",
            errno,
            strerror(errno)
        );

        (void)fclose(s_file);
        s_file = NULL;

        return ESP_FAIL;
    }

    s_start_us = esp_timer_get_time();
    s_last_us = s_start_us;

    s_has_last = false;
    s_last_current = 0.0f;
    s_last_power = 0.0f;

    s_charge_ah = 0.0;
    s_energy_wh = 0.0;

    s_records = 0;

    ESP_LOGI(TAG, "Novo ensaio: %s", s_file_path);

    return ESP_OK;
}

esp_err_t csv_logger_flush(void)
{
    if (!s_file) {
        return ESP_ERR_INVALID_STATE;
    }

    errno = 0;

    if (fflush(s_file) != 0 || ferror(s_file)) {
        ESP_LOGE(
            TAG,
            "Erro no fflush: errno=%d (%s)",
            errno,
            strerror(errno)
        );

        return ESP_FAIL;
    }

    return check_free_space();
}

esp_err_t csv_logger_log(
    float v,
    float i,
    float iref,
    float temp,
    float humidity,
    bool temp_valid,
    uint8_t dac,
    float vdac,
    float vref
)
{
    if (!s_file) {
        return ESP_ERR_INVALID_STATE;
    }

    int64_t now_us = esp_timer_get_time();

    double time_s =
        (now_us - s_start_us) / 1000000.0;

    float power = v * i;

    if (s_has_last) {
        double dt_h =
            (now_us - s_last_us) / 3600000000.0;

        s_charge_ah +=
            0.5 * (s_last_current + i) * dt_h;

        s_energy_wh +=
            0.5 * (s_last_power + power) * dt_h;
    }

    s_last_us = now_us;
    s_last_current = i;
    s_last_power = power;
    s_has_last = true;

    char t[24], bv[24], bi[24], ref[24];
    char pw[24], tc[24], hu[24];
    char dv[24], rv[24], ah[24], wh[24];

    num(t, sizeof(t), time_s, 3);
    num(bv, sizeof(bv), v, 4);
    num(bi, sizeof(bi), i, 4);
    num(ref, sizeof(ref), iref, 4);
    num(pw, sizeof(pw), power, 4);

    num(dv, sizeof(dv), vdac, 4);
    num(rv, sizeof(rv), vref, 4);

    num(ah, sizeof(ah), s_charge_ah, 6);
    num(wh, sizeof(wh), s_energy_wh, 6);

    if (temp_valid) {
        num(tc, sizeof(tc), temp, 2);
        num(hu, sizeof(hu), humidity, 2);
    } else {
        tc[0] = 0;
        hu[0] = 0;
    }

    errno = 0;

    int n = fprintf(
        s_file,
        "%s;%s;%s;%s;%s;%s;%s;%u;%s;%s;%s;%s\n",
        t,
        bv,
        bi,
        ref,
        pw,
        tc,
        hu,
        (unsigned int)dac,
        dv,
        rv,
        ah,
        wh
    );

    if (n < 0 || ferror(s_file)) {
        ESP_LOGE(
            TAG,
            "Erro de escrita CSV: errno=%d (%s)",
            errno,
            strerror(errno)
        );

        return ESP_FAIL;
    }

    s_records++;

    if (s_records % CSV_FLUSH_INTERVAL == 0U) {
        return csv_logger_flush();
    }

    return ESP_OK;
}

esp_err_t csv_logger_close(void)
{
    if (!s_file) {
        return ESP_OK;
    }

    FILE *f = s_file;
    s_file = NULL;

    errno = 0;

    int flush_ret = fflush(f);
    int flush_errno = errno;

    errno = 0;

    int close_ret = fclose(f);
    int close_errno = errno;

    if (flush_ret || close_ret) {
        ESP_LOGE(
            TAG,
            "Erro ao fechar CSV "
            "(flush=%d/errno=%d, close=%d/errno=%d)",
            flush_ret,
            flush_errno,
            close_ret,
            close_errno
        );

        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "CSV fechado: %s", s_file_path);

    return ESP_OK;
}

const char *csv_logger_get_path(void)
{
    return s_file_path;
}

static esp_err_t print_file(const char *path)
{
    if (!s_mounted) {
        return ESP_ERR_INVALID_STATE;
    }

    errno = 0;

    FILE *f = fopen(path, "r");

    if (!f) {
        ESP_LOGE(
            TAG,
            "Nao pode abrir %s: errno=%d (%s)",
            path,
            errno,
            strerror(errno)
        );

        return ESP_FAIL;
    }

    printf("\n===== CSV_BEGIN %s =====\n", path);

    char line[256];

    while (fgets(line, sizeof(line), f)) {
        fputs(line, stdout);
    }

    int read_err = ferror(f);
    int close_err = fclose(f);

    printf("===== CSV_END %s =====\n", path);

    return (read_err || close_err)
        ? ESP_FAIL
        : ESP_OK;
}

esp_err_t csv_logger_dump_to_console(void)
{
    if (!s_file_path[0]) {
        return ESP_ERR_INVALID_STATE;
    }

    if (s_file) {
        esp_err_t ret = csv_logger_flush();

        if (ret != ESP_OK) {
            return ret;
        }
    }

    return print_file(s_file_path);
}

esp_err_t csv_logger_dump_number(unsigned int number)
{
    if (s_file) {
        return ESP_ERR_INVALID_STATE;
    }

    char path[64];

    esp_err_t ret = path_from_number(
        number,
        path,
        sizeof(path)
    );

    if (ret != ESP_OK) {
        return ret;
    }

    return print_file(path);
}

esp_err_t csv_logger_list_files(void)
{
    if (!s_mounted) {
        return ESP_ERR_INVALID_STATE;
    }

    DIR *dir = opendir(CSV_BASE_PATH);

    if (!dir) {
        ESP_LOGE(
            TAG,
            "Falha ao listar SPIFFS: %s",
            strerror(errno)
        );

        return ESP_FAIL;
    }

    printf("\nArquivos no SPIFFS:\n");

    unsigned int count = 0;
    struct dirent *e;

    while ((e = readdir(dir)) != NULL) {

        if (e->d_name[0] == '.') {
            continue;
        }

        char path[96];

        int n = snprintf(
            path,
            sizeof(path),
            CSV_BASE_PATH "/%s",
            e->d_name
        );

        if (n < 0 || (size_t)n >= sizeof(path)) {
            continue;
        }

        struct stat st;

        if (stat(path, &st) == 0) {
            printf(
                "  %-30s %lu bytes\n",
                e->d_name,
                (unsigned long)st.st_size
            );
        } else {
            printf(
                "  %-30s (sem tamanho)\n",
                e->d_name
            );
        }

        count++;
    }

    closedir(dir);

    printf("Total: %u arquivo(s)\n", count);

    return ESP_OK;
}

esp_err_t csv_logger_delete_number(unsigned int number)
{
    if (!s_mounted || s_file) {
        return ESP_ERR_INVALID_STATE;
    }

    char path[64];

    esp_err_t ret = path_from_number(
        number,
        path,
        sizeof(path)
    );

    if (ret != ESP_OK) {
        return ret;
    }

    errno = 0;

    if (unlink(path) != 0) {
        ESP_LOGE(
            TAG,
            "Falha ao excluir %s: errno=%d (%s)",
            path,
            errno,
            strerror(errno)
        );

        return ESP_FAIL;
    }

    ESP_LOGW(
        TAG,
        "EXCLUIDO POR COMANDO EXPLICITO: %s",
        path
    );

    return csv_logger_print_storage_status();
}
