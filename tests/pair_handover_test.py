#!/usr/bin/env python3
"""Непрерывность угла при смене пары реперов (handover) на синтетической оптике.

Из CP1251 Src/main.c извлекаются глобальные переменные, таблицы и РЕАЛЬНЫЕ тела
функций конвейера кадра (copy_data, find_startpixel, mes_piks, BR4_C,
find_datablock, calc_sector, err_corr, calc_ang и вспомогательные функции выбора
угловой пары). tests/host/optical_sim_harness.c формирует кадры TSL1401CL
аналитически (размытие Гаусса x апертура пикселя через erf, дисторсия объектива,
виньетирование, шум АЦП), прокручивает диск с шагом 0.0005 град (~0.01 пикс)
через 4 сектора в обе стороны и измеряет ошибку угла относительно истинного
угла в пикселе offset.

Критерий: скачок ошибки между соседними кадрами в момент смены пары реперов
не больше порога (по умолчанию 0.5 угл. с), то есть угол непрерывен.

Запуск из корня:
    python3 tests/pair_handover_test.py              # проверка рабочего дерева
    python3 tests/pair_handover_test.py -v           # подробный журнал переключений
    python3 tests/pair_handover_test.py --source <(git show HEAD:Src/main.c | iconv -f utf-8 -t cp1251) --report
"""
from __future__ import annotations

import argparse
import os
import re
import shlex
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

PIPELINE_FUNCTIONS = [
    "void copy_data(",
    "void find_startpixel(",
    "float BR4_C (",
    "float mes_piks(",
    "unsigned short get_pix(",
    "void find_datablock(",
    "void calc_sector(",
    "void save_sector(",
    "void bit_err_corr(",
    "void err_corr(",
    # Выбор угловой пары (может отсутствовать в старых ревизиях main.c).
    "static int measure_neighbor_fiducial(",
    "static int select_angle_pair(",
    "static int calc_ang(",
]


def c_function(source: str, signature: str) -> str | None:
    """Тело функции по началу сигнатуры; прототипы (с ';' до '{') пропускаются."""
    pos = 0
    while True:
        start = source.find(signature, pos)
        if start < 0:
            return None
        brace = source.index("{", start)
        semi = source.find(";", start, brace)
        if semi == -1:
            break
        pos = semi + 1
    depth = 0
    for end in range(brace, len(source)):
        depth += (source[end] == "{") - (source[end] == "}")
        if depth == 0:
            return source[start:end + 1]
    raise ValueError(f"unbalanced braces in {signature!r}")


def build_harness(source: str) -> str:
    source = re.sub(r"/\*.*?\*/|//[^\n]*", "", source, flags=re.S)
    globals_ = source[source.index("#define M_PI ((float)"):source.index("void SystemClock_Config(void);")]
    history = re.search(r"^static uint8_t sector_history_valid[^;]*;", source, re.M).group()
    bodies, prototypes = [], []
    for signature in PIPELINE_FUNCTIONS:
        body = c_function(source, signature)
        if body is None:
            continue
        bodies.append(body)
        prototypes.append(body[:body.index("{")].strip() + ";")
    # Внутри main.c M_PI - float; для модели оптики нужен double.
    globals_ += "\n#define M_PI_D 3.14159265358979323846\n"
    if "static int select_angle_pair(" in source:
        globals_ += "#define HAVE_ANGLE_PAIR 1\n"
    harness = (ROOT / "tests/host/optical_sim_harness.c").read_text(encoding="utf-8")
    harness = harness.replace("/* EXTRACTED_GLOBALS */", globals_ + "\n" + history + "\n" + "\n".join(prototypes))
    return harness.replace("/* EXTRACTED_FUNCTIONS */", "\n\n".join(bodies))


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--source", type=Path, default=ROOT / "Src/main.c",
                        help="Src/main.c в кодировке CP1251 (по умолчанию рабочее дерево)")
    parser.add_argument("--max-switch-step", type=float, default=0.5,
                        help="допустимый скачок ошибки при смене пары, угл. с")
    parser.add_argument("--report", action="store_true",
                        help="только отчёт, без проверки порога")
    parser.add_argument("--offset", type=int, default=0,
                        help="точка съёма offset для всех кейсов (0 - своя у каждого кейса)")
    parser.add_argument("-v", "--verbose", action="store_true")
    args = parser.parse_args()

    source = args.source.read_bytes().decode("cp1251")
    harness = build_harness(source)
    with tempfile.TemporaryDirectory(prefix="pair_handover_") as tmp:
        c_path = Path(tmp) / "optical_sim.c"
        bin_path = Path(tmp) / "optical_sim"
        c_path.write_text(harness, encoding="utf-8")
        subprocess.run(
            ["cc", "-std=c99", "-O2", "-Wall", "-Wextra", "-Werror",
             "-Wno-unused-variable", "-Wno-unused-function", "-Wno-unused-but-set-variable",
             *shlex.split(os.environ.get("CFLAGS", "")),
             str(c_path), "-lm", "-o", str(bin_path)],
            check=True,
        )
        threshold = 1e9 if args.report else args.max_switch_step
        cmd = [str(bin_path), "-v" if args.verbose else "-q", repr(threshold), str(args.offset)]
        result = subprocess.run(cmd)
    if result.returncode != 0:
        print(f"FAIL: angle jumps by more than {args.max_switch_step}\" at fiducial pair handover")
        return 1
    if not args.report:
        print(f"Pair handover: angle continuous (<= {args.max_switch_step}\" step) for all optics cases OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
