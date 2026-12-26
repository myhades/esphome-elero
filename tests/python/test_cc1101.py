"""Exercise the actual driver and TX state machine against a scripted SPI bus."""

import shutil
import subprocess
from pathlib import Path

import pytest


def test_cc1101(tmp_path):
    compiler = shutil.which("cl") or shutil.which("g++") or shutil.which("clang++")
    if not compiler:
        pytest.skip("Run in a VS developer shell or install a C++17 compiler")
    root = Path(__file__).resolve().parents[2]
    src = root / "components/elero"
    for name in ("core/hal", "core/component", "core/log", "core/gpio", "core/helpers", "components/spi/spi"):
        stub = tmp_path / "esphome" / (name + ".h")
        stub.parent.mkdir(parents=True, exist_ok=True)
        stub.write_text('#include "fake_radio.h"\n')
    sources = [
        src / "driver/cc1101_driver.cpp",
        src / "driver/cc1101_tx_fsm.cpp",
        src / "protocol/elero_packet.cpp",
        src / "cover/cover_sm.cpp",
        root / "tests/cc1101.cpp",
        root / "tests/frames.cpp",
    ]
    exe = tmp_path / "radio.exe"
    if Path(compiler).stem.lower() == "cl":
        flags = ["/nologo", "/utf-8", "/EHsc", "/std:c++17", f"/Fe:{exe}"]
    else:
        flags = ["-std=c++17", "-o", str(exe)]
    includes = [f"-I{path}" for path in (src, root / "tests", tmp_path)]
    subprocess.run([compiler, *flags, *includes, *sources], cwd=tmp_path, check=True)
    subprocess.run([exe], cwd=tmp_path, check=True, timeout=10)
