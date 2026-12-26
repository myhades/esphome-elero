# Elero Raffstore for ESPHome

This component controls an Elero Venetian blind through a CC1101 on an
ESP32-S3. It exposes a native ESPHome cover, a manual status button and
optional RF diagnostics to Home Assistant. The radio profile and travel
times come from YAML. The component leaves legacy device records in NVS
untouched.

## Configuration

```yaml
external_components:
  - source: github://myhades/esphome-elero@main
    components: [elero]
    refresh: 0s
```

- `status_address` identifies the motor that sends status reports.
- `remote_address` and `channel` identify the transmitter.
- `command_address` is the default target for addressed commands. Setting
  `destination: status` selects the motor directly. A `0x44` button frame
  uses the channel on air, so an address override cannot isolate a motor
  on a shared channel.

UP, DOWN and STOP use three-frame bursts. CHECK
runs only on an explicit request. A successful TX means the radio completed
transmission. Motor feedback is tracked separately.

`feedback` waits for motor reports, with a movement timeout. With calibrated
`open_duration` and `close_duration`, `timed` estimates travel to the endpoint
and adds `endpoint_margin`. Home Assistant shows 0% closed and 100% open.
Before the first reference, the cover reports a 50% placeholder and
`position_source` reports `unknown`. Optional tilt buttons require both
tilt commands and `tilt: true`.

## Code layout

ESPHome loads [components/elero](components/elero) from the GitHub shorthand above.
`__init__.py` registers the radio. The four platform modules (`cover.py`,
`button.py`, `sensor.py` and `text_sensor.py`) validate YAML and generate C++ bindings.

| C++ sources | Responsibility |
| --- | --- |
| [driver/](components/elero/driver) | CC1101 SPI, reset, calibration, FIFO handling, transmission and recovery |
| [protocol/](components/elero/protocol) | Elero codec, packet framing, receiver matching and command profiles |
| [runtime/](components/elero/runtime) | ESPHome hub, interrupts, RF task, command queue, travel state and entity controls |

## Development

Run `uv run --directory scripts --frozen pytest -q` from the repository root
with a C++17 compiler available. The tests in [tests/](tests) cover simulated
SPI, RF captures, travel timing and ESPHome code generation without a device.
To reuse a virtual environment, set `UV_PROJECT_ENVIRONMENT` to its absolute path.

The Python project, lockfile and mise tasks live in [scripts/](scripts).
To enable the optional Gitleaks hook, run
`pre-commit install --config scripts/.pre-commit-config.yaml` from the root.

For local builds, point a private YAML at this repository's `components`
directory and keep a fixed build path. The ignored `scripts/config.dev.local.json`
can specify `python`, `config` and `device`. Run `python scripts/dev.py build`
to compile, `upload` to reuse the binary, or `deploy` for both. The optional
`baseline` fields `config`, `file` and `sha256` enable `rollback`.

Diagnostic modes are 0 for normal operation, 1 for receive only and 2 for
explicit debug bursts. Wait for `DIAG ... ready=1` before recording. Changing
mode cancels queued work and lets an in-flight frame finish. Modes reset
on reboot. The native logs include `RX_META`, `RX_ROUTE`, `RX_OFFSET` when
available, and `DIAG_RX`.

## Credits

Derived from [andyboeh/esphome-elero](https://github.com/andyboeh/esphome-elero).
The original copyright notice and [MIT license](LICENSE) apply.
