#!/usr/bin/env python3
"""Копирует собранную ESP-IDF прошивку под заданным именем."""

from pathlib import Path
import sys
import shutil

if len(sys.argv) != 2:
    raise SystemExit("Usage: python rename_fw.py <new_fw_name>")

name = sys.argv[1]
if Path(name).name != name:
    raise SystemExit("Имя файла не должно содержать путь")

project_dir = Path(__file__).resolve().parent
build_dir = project_dir / "build"
source = build_dir / "ETHERNET_RS485_Bridge.bin"
destination = build_dir / name

if not source.is_file():
    raise SystemExit(f"Файл прошивки не найден: {source}")

build_dir.mkdir(parents=True, exist_ok=True)
shutil.copy2(source, destination)
print(f"Прошивка скопирована: {destination}")
