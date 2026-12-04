#!/usr/bin/env python3
"""
Создаёт legacy combined-файл: APP + имя пакета + LittleFS image.

Все пути вычисляются относительно расположения этого скрипта, а не текущей
рабочей директории. Образ storage.bin должен быть предварительно создан ESP-IDF
целью littlefs_create_partition_image.
"""

from pathlib import Path
import shutil
import sys

PROJECT_DIR = Path(__file__).resolve().parent
BUILD_DIR = PROJECT_DIR / "build"

FW_NAME = sys.argv[1] if len(sys.argv) > 1 else "COR-Bridge.bin"
if Path(FW_NAME).name != FW_NAME:
    raise SystemExit("Имя выходного файла не должно содержать путь")

APP_BIN = BUILD_DIR / "ETHERNET_RS485_Bridge.bin"
FS_BIN = BUILD_DIR / "storage.bin"
OUTPUT = BUILD_DIR / FW_NAME

for required in (APP_BIN, FS_BIN):
    if not required.is_file():
        raise SystemExit(f"Не найден файл: {required}\nСначала выполните полную сборку ESP-IDF.")

BUILD_DIR.mkdir(parents=True, exist_ok=True)
marker = FW_NAME.encode("utf-8")

with OUTPUT.open("wb") as out:
    with APP_BIN.open("rb") as src:
        shutil.copyfileobj(src, out)
    out.write(marker)
    with FS_BIN.open("rb") as src:
        shutil.copyfileobj(src, out)

print(f"APP:      {APP_BIN}")
print(f"LittleFS: {FS_BIN}")
print(f"OUTPUT:   {OUTPUT}")
print(f"Размер:   {OUTPUT.stat().st_size} bytes")
