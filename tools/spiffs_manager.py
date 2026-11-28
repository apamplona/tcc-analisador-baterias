
#!/usr/bin/env python3
"""Gerenciador de backup e limpeza do SPIFFS do ESP32.

Executado no computador por uma tarefa do VS Code.
Nao formata a particao. A exclusao utiliza os comandos
de manutencao ja existentes no firmware.

Importante: o backup binario nao comprova, por si so,
a possibilidade de extracao individual dos arquivos.
"""

from __future__ import annotations

import argparse
import csv
import hashlib
import json
import re
import shutil
import subprocess
import sys
import time

from datetime import datetime
from pathlib import Path
from typing import Callable


ROOT = Path(__file__).resolve().parent.parent
DEFAULT_BACKUP_ROOT = Path.home() / "backups_esp32"

FILENAME_RE = re.compile(r"ensaio_(\d{3})\.csv\Z")
ITEM_RE = re.compile(r"^\s+(\S+)\s+(\d+) bytes\s*$")
COUNT_RE = re.compile(
    r"^Total:\s*(\d+) arquivo\(s\)\s*$",
    re.M
)

LIST_HEADER = "Arquivos no SPIFFS:"
DELETE_SUCCESS = (
    "EXCLUIDO POR COMANDO EXPLICITO: /spiffs/"
)


class SafetyError(RuntimeError):
    """Erro que interrompe o procedimento por seguranca."""


def parse_size(value: str) -> int:
    value = value.strip()

    match = re.fullmatch(
        r"(0[xX][0-9a-fA-F]+|\d+)\s*([KkMm]?)",
        value
    )

    if not match:
        raise SafetyError(
            f"Tamanho invalido na tabela de particoes: {value}"
        )

    number = int(
        match.group(1),
        0 if match.group(1).lower().startswith("0x") else 10
    )

    multipliers = {
        "": 1,
        "k": 1024,
        "m": 1024 * 1024
    }

    return number * multipliers[match.group(2).lower()]


def partition_from_csv(path: Path) -> tuple[int, int]:
    if not path.is_file():
        raise SafetyError(
            f"Tabela de particoes inexistente: {path}"
        )

    partitions = []

    with path.open(
        "r",
        encoding="utf-8-sig",
        newline=""
    ) as source:

        for row in csv.reader(source):
            if not row:
                continue

            if not row[0].strip():
                continue

            if row[0].lstrip().startswith("#"):
                continue

            row = [part.strip() for part in row]

            if len(row) < 5:
                raise SafetyError(
                    "Linha incompleta na tabela de particoes"
                )

            if (
                row[0] == "storage"
                and row[1] == "data"
                and row[2] == "spiffs"
            ):
                partitions.append(
                    (
                        parse_size(row[3]),
                        parse_size(row[4])
                    )
                )

    if len(partitions) != 1:
        raise SafetyError(
            "Esperada uma unica particao "
            "'storage,data,spiffs'"
        )

    offset, size = partitions[0]

    if (
        offset <= 0
        or size <= 0
        or offset % 4096
        or size % 4096
    ):
        raise SafetyError(
            "Offset ou tamanho de particao inesperados"
        )

    return offset, size


def parse_listing(reply: str) -> dict[str, int]:
    """Valida uma resposta completa do comando LISTAR."""

    if LIST_HEADER not in reply:
        raise SafetyError(
            "Resposta sem cabecalho 'Arquivos no SPIFFS:'"
        )

    body = reply.rsplit(LIST_HEADER, 1)[1]

    count = COUNT_RE.search(body)

    if not count:
        raise SafetyError(
            "Resposta LISTAR incompleta (sem Total)"
        )

    entries = body[:count.start()].splitlines()
    files = {}

    for line in entries:
        if not line.strip():
            continue

        match = ITEM_RE.fullmatch(line)

        if not match:
            raise SafetyError(
                f"Linha inesperada na listagem: {line}"
            )

        name, number_s = match.groups()
        num = FILENAME_RE.fullmatch(name)

        if not num:
            raise SafetyError(
                f"Arquivo nao reconhecido: {name}"
            )

        if not 1 <= int(num.group(1)) <= 999:
            raise SafetyError(
                f"Numero de ensaio invalido: {name}"
            )

        if name in files:
            raise SafetyError(
                f"Arquivo duplicado: {name}"
            )

        files[name] = int(number_s)

    if len(files) != int(count.group(1)):
        raise SafetyError(
            "LISTAR inconsistente: "
            f"total={count.group(1)}, "
            f"nomes={len(files)}"
        )

    return dict(sorted(files.items()))


def sha256(path: Path) -> str:
    digest = hashlib.sha256()

    with path.open("rb") as file:
        for chunk in iter(
            lambda: file.read(1024 * 1024),
            b""
        ):
            digest.update(chunk)

    return digest.hexdigest()


def write_json(path: Path, content: dict) -> None:
    temp = path.with_suffix(".json.tmp")

    temp.write_text(
        json.dumps(
            content,
            indent=2,
            ensure_ascii=False
        ) + "\n",
        encoding="utf-8"
    )

    temp.replace(path)


class EspConsole:
    """Canal serial para os comandos de manutencao."""

    def __init__(
        self,
        port: str,
        baud: int = 115200
    ) -> None:
        self.port = port
        self.baud = baud
        self._conn = None

    def __enter__(self):
        try:
            import serial
        except ImportError as exc:
            raise SafetyError(
                "pyserial ausente no Python selecionado"
            ) from exc

        conn = serial.Serial(
            port=None,
            baudrate=self.baud,
            timeout=0.15,
            write_timeout=3
        )

        conn.dtr = False
        conn.rts = False
        conn.port = self.port

        try:
            conn.open()
        except Exception as exc:
            raise SafetyError(
                f"Nao foi possivel abrir {self.port}. "
                "Feche o ESP-IDF Monitor. "
                f"Detalhe: {exc}"
            ) from exc

        self._conn = conn

        time.sleep(0.35)
        conn.reset_input_buffer()

        return self

    def __exit__(self, *_args):
        if self._conn is not None:
            self._conn.close()
            self._conn = None

    def request(
        self,
        command: str,
        matcher: Callable[[str], bool],
        timeout: float = 8.0
    ) -> str:

        if self._conn is None:
            raise SafetyError(
                "Porta serial nao esta aberta"
            )

        conn = self._conn
        conn.reset_input_buffer()

        conn.write(
            (command + "\n").encode("ascii")
        )

        conn.flush()

        response = bytearray()
        deadline = time.monotonic() + timeout

        while time.monotonic() < deadline:
            data = conn.read(
                conn.in_waiting or 1
            )

            if data:
                response.extend(data)

                content = response.decode(
                    "utf-8",
                    errors="replace"
                )

                if matcher(content):
                    return content

                if (
                    "EXCLUIR falhou:" in content
                    or "Comando invalido:" in content
                ):
                    raise SafetyError(
                        f"Firmware recusou {command}:\n"
                        f"{content[-1500:]}"
                    )

                if len(response) > 128000:
                    raise SafetyError(
                        "Resposta serial acima do limite"
                    )

        raise SafetyError(
            f"Sem resposta completa para {command}:\n"
            + response[-1500:].decode(
                "utf-8",
                errors="replace"
            )
        )

    def require_maintenance(self) -> None:
        text = self.request(
            "AJUDA",
            lambda t: (
                "MODO DE MANUTENCAO "
                "(DESCARGA DESLIGADA)" in t
                and
                "ATENCAO: faca backup antes de "
                "excluir arquivos." in t
            ),
            timeout=12
        )

        if "MODO DE MANUTENCAO" not in text:
            raise SafetyError(
                "Firmware nao esta em modo de manutencao"
            )

    def list_files(self) -> dict[str, int]:
        response = self.request(
            "LISTAR",
            lambda t: bool(COUNT_RE.search(t)),
            timeout=10
        )

        return parse_listing(response)

    def delete(self, name: str) -> None:
        match = FILENAME_RE.fullmatch(name)

        if not match:
            raise SafetyError(
                f"Nome nao autorizado: {name}"
            )

        number = match.group(1)

        response = self.request(
            f"EXCLUIR {number} CONFIRMO_BACKUP",
            lambda t: (
                DELETE_SUCCESS + name in t
                and "SPIFFS: total=" in t
            ),
            timeout=12
        )

        if DELETE_SUCCESS + name not in response:
            raise SafetyError(
                f"Exclusao sem confirmacao: {name}"
            )


def esptool_read(
    port: str,
    flash_baud: int,
    offset: int,
    size: int,
    dest: Path
) -> None:

    command = [
        sys.executable,
        "-m", "esptool",
        "--chip", "esp32",
        "--port", port,
        "--baud", str(flash_baud),
        "read-flash",
        hex(offset),
        hex(size),
        str(dest)
    ]

    print(
        "Lendo particao SPIFFS com esptool..."
    )

    try:
        subprocess.run(
            command,
            check=True
        )
    except subprocess.CalledProcessError as exc:
        raise SafetyError(
            "Falha no esptool. "
            "Nenhuma exclusao sera executada."
        ) from exc

    if not dest.is_file():
        raise SafetyError(
            "Arquivo de backup nao foi criado"
        )

    if dest.stat().st_size != size:
        raise SafetyError(
            f"Imagem incompleta: esperado {size}, "
            f"obtido {dest.stat().st_size} bytes"
        )


def create_backup(
    port: str,
    flash_baud: int,
    offset: int,
    size: int,
    root: Path,
    files_before: dict[str, int]
) -> tuple[Path, dict]:

    directory = (
        root /
        datetime.now().strftime(
            "%Y%m%d_%H%M%S_%f"
        )
    )

    directory.mkdir(
        parents=True,
        exist_ok=False
    )

    bin_path = directory / "spiffs_completo.bin"
    duplicate = directory / "spiffs_completo_copia.bin"
    manifest_path = directory / "manifesto.json"

    manifest = {
        "estado": "backup_em_andamento",
        "tipo": "imagem_binaria_spiffs",
        "porta": port,
        "particao": {
            "offset": hex(offset),
            "tamanho_bytes": size
        },
        "arquivos_antes_do_backup": files_before,
        "observacao": (
            "Copias binarias identicas. "
            "A extracao individual dos CSVs "
            "nao foi verificada. "
            "Arquivos criados apos a leitura "
            "nao sao excluidos."
        )
    }

    write_json(
        manifest_path,
        manifest
    )

    esptool_read(
        port,
        flash_baud,
        offset,
        size,
        bin_path
    )

    primary_hash = sha256(bin_path)

    shutil.copyfile(
        bin_path,
        duplicate
    )

    if (
        duplicate.stat().st_size != size
        or sha256(duplicate) != primary_hash
    ):
        raise SafetyError(
            "Falha ao validar a segunda copia"
        )

    manifest.update({
        "estado": "backup_binario_verificado",
        "sha256": primary_hash,
        "imagens": [
            bin_path.name,
            duplicate.name
        ]
    })

    write_json(
        manifest_path,
        manifest
    )

    print(
        f"\nBACKUP BINARIO SALVO: {bin_path}"
    )

    print(
        f"SEGUNDA COPIA: {duplicate}"
    )

    print(f"SHA-256: {primary_hash}")

    print(
        "ATENCAO: a recuperacao individual "
        "dos CSVs ainda nao foi testada."
    )

    return directory, manifest


def display_listing(
    files: dict[str, int]
) -> None:

    if not files:
        print(
            "SPIFFS sem arquivos listados."
        )
        return

    print(
        f"Arquivos encontrados: {len(files)}"
    )

    for name, size in files.items():
        print(
            f"  {name:<18} {size:>9} bytes"
        )


def clean_only_backed_up(
    console: EspConsole,
    original: dict[str, int],
    after: dict[str, int],
    confirmation: str,
    backup_dir: Path,
    manifest: dict
) -> dict[str, int]:

    # Verifica arquivos anteriores ao backup.
    for name, size in original.items():
        if after.get(name) != size:
            raise SafetyError(
                f"Arquivo mudou apos backup: {name}. "
                "Nada sera excluido."
            )

    # Arquivos novos nao devem ser apagados.
    new_files = {
        name: size
        for name, size in after.items()
        if name not in original
    }

    print(
        "\nArquivos identificados "
        f"antes do backup: {len(original)}"
    )

    display_listing(original)

    if new_files:
        print(
            "\nArquivos novos: "
            "NAO serao apagados"
        )

        display_listing(new_files)

    print(
        "\nA imagem binaria foi preservada, "
        "mas a extracao individual dos CSVs "
        "nao foi testada."
    )

    print(
        "A limpeza usa EXCLUIR individualmente. "
        "A particao nao sera formatada."
    )

    expected = f"APAGAR {len(original)}"

    if confirmation != expected:
        print(
            "Exclusao cancelada. "
            "Backup preservado."
        )
        return after

    manifest["estado"] = "exclusao_iniciada"
    manifest["arquivos_depois_do_backup"] = after
    manifest["arquivos_adicionais_preservados"] = new_files
    manifest["arquivos_excluidos"] = []

    write_json(
        backup_dir / "manifesto.json",
        manifest
    )

    for name in original:
        console.delete(name)

        manifest["arquivos_excluidos"].append(name)

        write_json(
            backup_dir / "manifesto.json",
            manifest
        )

        print(
            f"Excluido e confirmado: {name}"
        )

    remaining = console.list_files()

    if remaining != new_files:
        raise SafetyError(
            "Listagem final diferente "
            f"do esperado: {remaining}"
        )

    manifest["estado"] = "limpeza_confirmada"
    manifest["arquivos_restantes"] = remaining

    write_json(
        backup_dir / "manifesto.json",
        manifest
    )

    print(
        "\nLimpeza confirmada."
    )

    display_listing(remaining)

    return remaining


def operation(
    action: str,
    port: str,
    baud: int,
    flash_baud: int,
    partition_table: Path,
    backup_root: Path,
    input_fn: Callable[[str], str] = input
) -> None:

    if action == "menu":
        print(
            "\nESP32 / SPIFFS - Gerenciador"
        )

        print("  1) Listar arquivos")
        print("  2) Backup binario")
        print(
            "  3) Backup binario e limpar"
        )

        selected = input_fn(
            "Escolha 1, 2 ou 3: "
        ).strip()

        actions = {
            "1": "list",
            "2": "backup",
            "3": "backup-clean"
        }

        action = actions.get(
            selected,
            ""
        )

        if not action:
            print("Cancelado.")
            return

    if action not in (
        "list",
        "backup",
        "backup-clean"
    ):
        raise SafetyError(
            "Acao desconhecida"
        )

    if action != "list":
        print(
            "\nATENCAO: o esptool reinicia "
            "o ESP32 apos o backup."
        )

        print(
            "Desligue a descarga e "
            "desconecte a bateria "
            "da carga eletronica."
        )

        answer = input_fn(
            "Digite DESCARGA DESLIGADA "
            "para prosseguir: "
        ).strip()

        if answer != "DESCARGA DESLIGADA":
            print(
                "Operacao cancelada."
            )
            return

    # Consulta inicial ao firmware.
    with EspConsole(port, baud) as console:
        console.require_maintenance()
        original = console.list_files()

    print(
        "\nListagem inicial do SPIFFS:"
    )

    display_listing(original)

    if action == "list":
        return

    if not original:
        print(
            "Nenhum ensaio encontrado. "
            "Backup nao necessario."
        )
        return

    # Descobre endereco e tamanho da particao.
    offset, size = partition_from_csv(
        partition_table
    )

    # Cria e verifica duas copias binarias.
    directory, manifest = create_backup(
        port,
        flash_baud,
        offset,
        size,
        backup_root,
        original
    )

    # Reabre a serial apos o esptool.
    with EspConsole(port, baud) as console:
        console.require_maintenance()
        after = console.list_files()

        # Verifica alteracoes apos o reset.
        for name, original_size in original.items():
            if after.get(name) != original_size:
                manifest["estado"] = (
                    "arquivo_modificado_apos_backup"
                )

                manifest[
                    "arquivos_depois_do_backup"
                ] = after

                write_json(
                    directory / "manifesto.json",
                    manifest
                )

                raise SafetyError(
                    f"O arquivo {name} mudou. "
                    "Nenhum arquivo sera apagado."
                )

        # Preserva arquivos novos.
        new_files = {
            name: size
            for name, size in after.items()
            if name not in original
        }

        manifest[
            "arquivos_depois_do_backup"
        ] = after

        manifest[
            "arquivos_adicionais_preservados"
        ] = new_files

        write_json(
            directory / "manifesto.json",
            manifest
        )

        if action == "backup":
            print(
                "\nBackup finalizado. "
                "Nenhum arquivo foi excluido."
            )
            return

        expected = f"APAGAR {len(original)}"

        user_confirmation = input_fn(
            f"\nDigite {expected} para excluir "
            f"somente os {len(original)} "
            "arquivos anteriores ao backup: "
        ).strip()

        clean_only_backed_up(
            console,
            original,
            after,
            user_confirmation,
            directory,
            manifest
        )


def main(
    argv: list[str] | None = None
) -> int:

    parser = argparse.ArgumentParser(
        description=(
            "Backup e limpeza do SPIFFS ESP32"
        )
    )

    parser.add_argument(
        "--action",
        default="menu",
        choices=[
            "menu",
            "list",
            "backup",
            "backup-clean"
        ]
    )

    parser.add_argument(
        "--port",
        default="COM3"
    )

    parser.add_argument(
        "--baud",
        type=int,
        default=115200
    )

    parser.add_argument(
        "--flash-baud",
        type=int,
        default=460800
    )

    parser.add_argument(
        "--partitions",
        type=Path,
        default=ROOT / "partitions.csv"
    )

    parser.add_argument(
        "--backup-dir",
        type=Path,
        default=DEFAULT_BACKUP_ROOT
    )

    args = parser.parse_args(argv)

    try:
        operation(
            args.action,
            args.port,
            args.baud,
            args.flash_baud,
            args.partitions,
            args.backup_dir
        )

    except (SafetyError, OSError) as exc:
        print(
            f"\nOPERACAO INTERROMPIDA: {exc}",
            file=sys.stderr
        )

        print(
            "Confira o manifesto antes "
            "de repetir qualquer exclusao.",
            file=sys.stderr
        )

        return 1

    return 0


if __name__ == "__main__":
    sys.exit(main())
