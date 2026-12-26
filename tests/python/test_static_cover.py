"""Validate platform loading and generated ESPHome sources without a device."""

import subprocess
import sys
from pathlib import Path

import pytest
import yaml
from elero.cover import ACTION_SCHEMA


def test_frame_headers():
    for frame, type2, hop in [(0x44, 0x10, 0), (0x69, 0, 10), (0x6A, 0, 10)]:
        action = ACTION_SCHEMA({"command": 0x21, "type": frame})
        assert (action["type2"], action["hop"]) == (type2, hop)


@pytest.fixture
def config():
    root = Path(__file__).resolve().parents[2]
    config = yaml.safe_load((root / "tests/test.esp32-s3-n16r8.yaml").read_text(encoding="utf-8"))
    config["external_components"][0]["source"]["path"] = str(root / "components")
    return config


def generate(config, tmp_path):
    config["esphome"]["build_path"] = str(tmp_path / "build")
    path = tmp_path / "test.yaml"
    path.write_text(yaml.safe_dump(config, sort_keys=False))
    result = subprocess.run(
        [sys.executable, "-m", "esphome", "compile", "--only-generate", str(path)], capture_output=True, text=True
    )
    assert result.returncode == 0, result.stdout + result.stderr
    return tmp_path / "build/src"


def test_complete_native_codegen(config, tmp_path):
    config["cover"][0].update(state_strategy="timed", open_duration="27s", close_duration="29s")
    src = generate(config, tmp_path)
    source = (src / "main.cpp").read_text(encoding="utf-8")
    assert source.count("App.register_cover(") == 1
    assert "set_travel_times(27000, 29000, 2000)" in source
    assert ".up = elero::RfAction{" in source and ".command = 33" in source
    assert ".use_status_address = true" in source.split(".check = elero::RfAction{")[1].split("}")[0]
    assert "radio->add_cover(raffstore)" in source
    assert "DeviceRegistry" not in source
    assert "NvsDeviceConfig" not in source
    assert "TiltStepButton(" not in source
    assert source.count("App.register_button(") == 1
    assert "elero::RefreshButton(raffstore)" in source
    assert "set_rssi_sensor(" in source
    assert "set_position_source_sensor(" in source
    assert ".supports_tilt = false" in source
    assert ".tilt_up =" not in source
    assert "debug_send(command, frame_type, type2, hop" in source
    generated = src / "esphome/components/elero"
    component = Path(__file__).resolve().parents[2] / "components/elero"

    def sources(folder):
        return {f.relative_to(folder) for f in folder.rglob("*") if f.suffix in {".h", ".cpp"}}

    assert sources(generated) == sources(component)


@pytest.mark.parametrize("with_cover", [False, True])
def test_optional_platforms(config, tmp_path, with_cover):
    for key in ("api", "button", "sensor", "text_sensor"):
        del config[key]
    if not with_cover:
        del config["cover"]
    runtime = generate(config, tmp_path) / "esphome/components/elero/runtime"
    assert (runtime / "hub.cpp").is_file()
    assert not (runtime / "buttons.h").exists()
    for name in ("cover.cpp", "cover.h", "cover_sm.cpp", "cover_sm.h"):
        assert (runtime / name).is_file() == with_cover
