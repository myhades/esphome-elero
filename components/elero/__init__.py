"""CC1101 hub for statically configured Raffstore covers."""

import hashlib
from pathlib import Path

import esphome.codegen as cg
import esphome.config_validation as cv
from esphome import loader, pins
from esphome.components import spi
from esphome.const import CONF_CLK_PIN, CONF_ID, CONF_MISO_PIN, CONF_MOSI_PIN, CONF_SPI_ID
from esphome.core import CORE

DEPENDENCIES = ["spi", "esp32"]
elero_ns = cg.esphome_ns.namespace("elero")
elero = elero_ns.class_("Elero", cg.Component)
CC1101Driver = elero_ns.class_("CC1101Driver", spi.SPIDevice)

CONFIG_SCHEMA = cv.All(
    cv.require_esphome_version(2026, 9, 1),
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(elero),
            cv.GenerateID("driver_id"): cv.declare_id(CC1101Driver),
            cv.Required("gdo0_pin"): pins.gpio_input_pin_schema,
            cv.Optional("freq0", default=0x7A): cv.hex_uint8_t,
            cv.Optional("freq1", default=0x71): cv.hex_uint8_t,
            cv.Optional("freq2", default=0x21): cv.hex_uint8_t,
        }
    )
    .extend(cv.COMPONENT_SCHEMA)
    .extend(spi.spi_device_schema(cs_pin_required=True)),
)

FINAL_VALIDATE_SCHEMA = spi.final_validate_device_schema("elero", require_mosi=True, require_miso=True)


def FILTER_SOURCE_FILES():
    if "cover/elero" not in CORE.loaded_platforms:
        yield from ("runtime/cover.h", "runtime/cover.cpp", "runtime/cover_sm.h", "runtime/cover_sm.cpp")
    if "button/elero" not in CORE.loaded_platforms:
        yield "runtime/buttons.h"


async def to_code(config):
    # Collect C++ sources from driver/, protocol/ and runtime/.
    loader.get_component("elero").recursive_sources = True
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    driver = cg.new_Pvariable(config["driver_id"])
    await spi.register_spi_device(driver, config)
    # Reuse the same GPIO objects. This runs before App.setup() hands the bus to SPI.
    bus = next(b for b in CORE.config["spi"] if b[CONF_ID] == config[CONF_SPI_ID])
    clk, si, so = [await cg.get_variable(bus[k][CONF_ID]) for k in (CONF_CLK_PIN, CONF_MOSI_PIN, CONF_MISO_PIN)]
    cg.add(driver.prepare_spi(clk, si, so))
    for key in ("freq0", "freq1", "freq2"):
        cg.add(getattr(driver, f"set_{key}")(config[key]))
        cg.add(getattr(var, f"set_{key}")(config[key]))
    cg.add(var.set_driver(driver))
    cg.add(var.set_irq_pin(await cg.gpio_pin_expression(config["gdo0_pin"])))
    digest = hashlib.sha256()
    root = Path(__file__).resolve().parent
    for source in sorted(root.rglob("*")):
        if source.is_file() and source.suffix in {".cpp", ".h", ".py"}:
            digest.update(source.relative_to(root).as_posix().encode())
            digest.update(source.read_bytes().replace(b"\r\n", b"\n"))
    cg.add(var.set_version(f"raffstore+{digest.hexdigest()[:12]}"))
