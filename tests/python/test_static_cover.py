"""Optional smoke checks: configuration and actual ESPHome code generation only."""

from elero.cover import ACTION_SCHEMA


def test_frame_headers():
    for frame, type2, hop in [(0x44, 0x10, 0), (0x69, 0, 10), (0x6A, 0, 10)]:
        action = ACTION_SCHEMA({"command": 0x21, "type": frame})
        assert (action["type2"], action["hop"]) == (type2, hop)


def test_complete_native_codegen(tmp_path):
    """Exercise actual ESPHome loading, validation, entity registration and actions."""
    import subprocess
    import sys
    from pathlib import Path

    import yaml

    root = Path(__file__).resolve().parents[2]
    config = yaml.safe_load((root / "tests/test.esp32-s3-n16r8.yaml").read_text(encoding="utf-8"))
    config["external_components"][0]["source"]["path"] = str(root / "components")
    config["esphome"]["build_path"] = str(tmp_path / "build")
    device = config["cover"][0]
    device.update(state_strategy="timed", open_duration="27s", close_duration="29s")
    path = tmp_path / "test.yaml"
    path.write_text(yaml.safe_dump(config, sort_keys=False))
    result = subprocess.run(
        [sys.executable, "-m", "esphome", "compile", "--only-generate", str(path)], capture_output=True, text=True
    )
    assert result.returncode == 0, result.stdout + result.stderr
    source = (tmp_path / "build/src/main.cpp").read_text(encoding="utf-8")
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
    generated = tmp_path / "build/src/esphome/components/elero"
    component = root / "components/elero"
    for folder in ("driver", "protocol", "cover", "button"):
        headers_and_sources = [f for f in (component / folder).iterdir() if f.suffix in {".h", ".cpp"}]
        assert headers_and_sources
        for file in headers_and_sources:
            assert (generated / folder / file.name).is_file()
            assert not (generated / file.name).exists()
