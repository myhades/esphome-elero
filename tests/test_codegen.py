"""Validate platform loading and generated ESPHome sources without a device."""

import subprocess
import sys
from pathlib import Path

import pytest
import yaml
from elero.cover import ACTION_SCHEMA, TRAVEL_SCHEMA

from esphome import config_validation as cv


def test_frame_headers():
    for frame, type2, hop in [(0x44, 0x10, 0), (0x69, 0, 10), (0x6A, 0, 10)]:
        action = ACTION_SCHEMA({"command": 0x21, "type": frame})
        assert (action["type2"], action["hop"]) == (type2, hop)
        assert action["payload_2"] == (3 if frame == 0x44 else 4)
        explicit = ACTION_SCHEMA({"command": 0x20, "type": frame, "payload_2": 1})
        assert explicit["payload_2"] == 1
    assert TRAVEL_SCHEMA({"command": 0x21, "type": 0x44})["packets"] == 3
    for invalid in (0, 4):
        with pytest.raises(cv.Invalid):
            TRAVEL_SCHEMA({"command": 0x21, "type": 0x6A, "packets": invalid})


@pytest.fixture
def config():
    root = Path(__file__).resolve().parents[1]
    config = yaml.safe_load((root / "tests/firmware.yaml").read_text(encoding="utf-8"))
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
    profile = source.split("set_profile(elero::RfProfile{")[1]
    assert ".command_address = 3145729," in profile and ".channel = 33," in profile
    for action, command in (("up", 33), ("down", 65), ("stop", 16), ("check", 0)):
        fields = profile.split(f".{action} = elero::RfAction{{")[1].split("}")[0]
        assert f".command = {command}," in fields and ".type = 106," in fields and ".packets = 1" in fields
        if action == "check":
            assert ".use_status_address = true" in fields
            assert ".type2 = 0," in fields and ".hop = 10," in fields and ".payload_2 = 4," in fields
        else:
            assert ".type2 = 16," in fields and ".hop = 0," in fields and ".payload_2 = 1," in fields
    assert "radio->add_cover(raffstore)" in source
    assert "TiltStepButton(" not in source
    assert source.count("App.register_button(") == 1
    assert "elero::RefreshButton(raffstore)" in source
    assert "set_rssi_sensor(" in source
    assert "set_position_source_sensor(" in source
    assert ".supports_tilt = false" in source
    assert ".tilt_up =" not in source
    assert "debug_send(command, frame_type, type2, hop" in source
    generated = src / "esphome/components/elero"
    component = Path(__file__).resolve().parents[1] / "components/elero"

    def sources(folder):
        return {f.relative_to(folder) for f in folder.rglob("*") if f.suffix in {".h", ".cpp"}}

    assert sources(generated) == sources(component)


def test_legacy_channel_profile(config, tmp_path):
    cover = config["cover"][0]
    cover["command_address"] = 0x200001
    for action in ("up", "down", "stop"):
        cover["commands"][action] = {"command": cover["commands"][action]["command"], "type": 0x44}
    source = (generate(config, tmp_path) / "main.cpp").read_text(encoding="utf-8")
    assert ".command_address = 2097153," in source
    assert source.count(".packets = 3") == 3
    assert source.count(".payload_2 = 3,") == 3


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
