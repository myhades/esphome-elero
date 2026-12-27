# Elero Raffstore

ESPHome component for controlling Elero Venetian blinds with an ESP32-S3 and a CC1101.

## Layout

- [components/elero](components/elero) — CC1101 driver, Elero protocol and ESPHome runtime
- [scripts](scripts) — local builds and deployment
- [tests](tests) — simulated radio, captured frames and firmware build checks

## Usage

```yaml
external_components:
  - source: github://myhades/esphome-elero@stable
    components: [elero]
    refresh: 0s
```

`stable` follows published, non-prerelease versions. Use `@main` for development.
See [tests/firmware.yaml](tests/firmware.yaml) for the SPI, radio and cover settings.
Use your own pins, paired addresses, channel and travel times.

Run `uv run --directory scripts --locked pytest -q` with a C++17 compiler.
Build locally with `python scripts/dev.py build <device.yaml>`.

## Releases

Use Conventional Commits. The Release workflow groups `feat` under New and `fix` under Fixes.
Update the version in `scripts/pyproject.toml` and `scripts/uv.lock` on main.
Run Release with the version number (without `v`) to preview notes.
Select Publish to run CI, publish the tag and advance `stable` after verification.
