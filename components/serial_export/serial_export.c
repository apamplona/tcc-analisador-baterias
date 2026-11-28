#include "serial_export.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_system.h"
#include "csv_logger.h"

#define COMMAND_BUFFER_SIZE 96

static const char *TAG = "SERIAL_EXPORT";

static char command_buffer[COMMAND_BUFFER_SIZE];
static size_t command_length = 0;

static void print_help(void)
{
    printf(
        "\nMODO DE MANUTENCAO (DESCARGA DESLIGADA)\n"
        "  AJUDA                           - exibe comandos\n"
        "  STATUS                          - ocupacao do SPIFFS\n"
        "  LISTAR                          - lista arquivos e tamanhos\n"
        "  EXPORTAR 026                    - imprime ensaio_026.csv\n"
        "  EXCLUIR 026 CONFIRMO_BACKUP     - exclui este arquivo\n"
        "  REINICIAR                       - reinicia o ESP32\n"
        "\nATENCAO: faca backup antes de excluir arquivos.\n\n"
    );
}

static void process_command(const char *command)
{
    if (
        strcmp(command, "AJUDA") == 0 ||
        strcmp(command, "?") == 0
    ) {
        print_help();
        return;
    }

    if (strcmp(command, "STATUS") == 0) {
        (void)csv_logger_print_storage_status();
        return;
    }

    if (strcmp(command, "LISTAR") == 0) {
        (void)csv_logger_list_files();
        return;
    }

    if (strcmp(command, "REINICIAR") == 0) {
        ESP_LOGW(
            TAG,
            "Reinicializacao solicitada pelo operador"
        );

        esp_restart();
        return;
    }

    unsigned int file_number = 0;

    char confirmation[32] = {0};
    char extra = '\0';

    if (
        sscanf(
            command,
            "EXPORTAR %u %c",
            &file_number,
            &extra
        ) == 1
    ) {
        esp_err_t ret =
            csv_logger_dump_number(file_number);

        if (ret != ESP_OK) {
            ESP_LOGE(
                TAG,
                "EXPORTAR falhou: %s",
                esp_err_to_name(ret)
            );
        }

        return;
    }

    if (
        sscanf(
            command,
            "EXCLUIR %u %31s %c",
            &file_number,
            confirmation,
            &extra
        ) == 2 &&
        strcmp(confirmation, "CONFIRMO_BACKUP") == 0
    ) {
        esp_err_t ret =
            csv_logger_delete_number(file_number);

        if (ret != ESP_OK) {
            ESP_LOGE(
                TAG,
                "EXCLUIR falhou: %s",
                esp_err_to_name(ret)
            );
        }

        return;
    }

    ESP_LOGW(
        TAG,
        "Comando invalido: %s",
        command
    );

    print_help();
}

esp_err_t serial_export_init(void)
{
    command_length = 0;

    memset(
        command_buffer,
        0,
        sizeof(command_buffer)
    );

    print_help();

    return ESP_OK;
}

void serial_export_poll(void)
{
    int character;

    while ((character = getchar()) != EOF) {

        if (
            character == '\n' ||
            character == '\r'
        ) {
            if (command_length > 0) {

                command_buffer[command_length] = '\0';

                process_command(command_buffer);

                command_length = 0;

                memset(
                    command_buffer,
                    0,
                    sizeof(command_buffer)
                );
            }

            continue;
        }

        if (
            character == 8 ||
            character == 127
        ) {
            if (command_length > 0) {
                command_length--;
                command_buffer[command_length] = '\0';
            }

            continue;
        }

        if (
            character >= 32 &&
            character <= 126
        ) {
            if (
                command_length <
                COMMAND_BUFFER_SIZE - 1
            ) {
                command_buffer[command_length++] =
                    (char)character;

            } else {

                command_length = 0;

                memset(
                    command_buffer,
                    0,
                    sizeof(command_buffer)
                );

                ESP_LOGW(
                    TAG,
                    "Comando serial excedeu limite"
                );
            }
        }
    }

    clearerr(stdin);
}
