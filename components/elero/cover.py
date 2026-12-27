"""Static native cover, with explicit RF actions and honest state provenance."""

import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.components import cover
from esphome.const import CONF_ID

from . import elero, elero_ns

DEPENDENCIES = ["elero"]
YamlCover = elero_ns.class_("YamlCover", cover.Cover, cg.Component)
RfProfile = elero_ns.struct("RfProfile")
RfAction = elero_ns.struct("RfAction")
ACTIONS = ("up", "down", "stop", "check", "tilt_up", "tilt_down")
ADDRESS = cv.hex_int_range(min=1, max=0xFFFFFF)
DURATION = cv.All(cv.positive_time_period_milliseconds, cv.Range(max=cv.TimePeriod(milliseconds=120000)))


def action_header_defaults(config):
    button = config["type"] == 0x44
    config.setdefault("type2", 0x10 if button else 0)
    config.setdefault("hop", 0 if button else 0x0A)
    config.setdefault("payload_2", 3 if button else 4)
    return config


ACTION_FIELDS = cv.Schema(
    {
        cv.Required("command"): cv.hex_uint8_t,
        cv.Required("type"): cv.All(cv.hex_uint8_t, cv.one_of(0x44, 0x69, 0x6A)),
        cv.Optional("type2"): cv.hex_uint8_t,
        cv.Optional("hop"): cv.hex_uint8_t,
        cv.Optional("payload_1", default=0): cv.hex_uint8_t,
        cv.Optional("payload_2"): cv.hex_uint8_t,
        cv.Optional("destination", default="command"): cv.one_of("command", "status"),
    }
)
ACTION_SCHEMA = cv.All(ACTION_FIELDS, action_header_defaults)
TRAVEL_SCHEMA = cv.All(
    ACTION_FIELDS.extend({cv.Optional("packets", default=3): cv.int_range(min=1, max=3)}),
    action_header_defaults,
)


def validate_profile(config):
    config.setdefault("command_address", config["status_address"])
    opening = config["open_duration"].total_milliseconds
    closing = config["close_duration"].total_milliseconds
    if bool(opening) != bool(closing):
        raise cv.Invalid("Set both travel durations, or leave both at 0s")
    if config["state_strategy"] == "timed" and not (opening and closing):
        raise cv.Invalid("timed state strategy requires calibrated open_duration and close_duration")
    if config["tilt"] and not all(k in config["commands"] for k in ("tilt_up", "tilt_down")):
        raise cv.Invalid("tilt: true requires commands.tilt_up and commands.tilt_down")
    return config


CONFIG_SCHEMA = cv.All(
    cover.cover_schema(YamlCover)
    .extend(
        {
            cv.GenerateID("elero_id"): cv.use_id(elero),
            cv.Required("status_address"): ADDRESS,
            cv.Required("remote_address"): ADDRESS,
            cv.Optional("command_address"): ADDRESS,
            cv.Required("channel"): cv.int_range(min=0, max=255),
            cv.Optional("open_duration", default="0s"): DURATION,
            cv.Optional("close_duration", default="0s"): DURATION,
            cv.Optional("state_strategy", default="feedback"): cv.one_of("feedback", "timed"),
            cv.Optional("endpoint_margin", default="2s"): cv.All(
                cv.positive_time_period_milliseconds,
                cv.Range(min=cv.TimePeriod(milliseconds=1), max=cv.TimePeriod(milliseconds=30000)),
            ),
            cv.Optional("tilt", default=False): cv.boolean,
            cv.Required("commands"): cv.Schema(
                {
                    **{cv.Required(action): TRAVEL_SCHEMA for action in ("up", "down", "stop")},
                    cv.Required("check"): ACTION_SCHEMA,
                    **{cv.Optional(action): TRAVEL_SCHEMA for action in ("tilt_up", "tilt_down")},
                }
            ),
        }
    )
    .extend(cv.COMPONENT_SCHEMA),
    validate_profile,
)


def final_validate(config):
    from esphome import final_validate as fv

    covers = fv.full_config.get().get("cover", [])
    peers = [c for c in covers if c.get("platform") == "elero"]
    addresses = [c["status_address"] for c in peers]
    if len(addresses) != len(set(addresses)):
        raise cv.Invalid("Each Elero cover needs a unique status_address")
    return config


FINAL_VALIDATE_SCHEMA = final_validate


def action_config(action):
    return cg.StructInitializer(
        RfAction,
        *((key, int(action[key])) for key in ("command", "type", "type2", "hop", "payload_1", "payload_2")),
        ("use_status_address", action["destination"] == "status"),
        ("packets", action.get("packets", 1)),
    )


async def to_code(config):
    cg.add_define("USE_ELERO_COVER")
    hub = await cg.get_variable(config["elero_id"])
    var = cg.new_Pvariable(config[CONF_ID], hub)
    await cg.register_component(var, config)
    await cover.register_cover(var, config)
    commands = config["commands"]
    profile = cg.StructInitializer(
        RfProfile,
        *((key, int(config[key])) for key in ("status_address", "command_address", "remote_address", "channel")),
        ("supports_tilt", config["tilt"]),
        *((action, action_config(commands[action])) for action in ACTIONS if action in commands),
    )
    cg.add(var.set_profile(profile))
    cg.add(
        var.set_travel_times(
            config["open_duration"].total_milliseconds,
            config["close_duration"].total_milliseconds,
            config["endpoint_margin"].total_milliseconds if config["state_strategy"] == "timed" else 0,
        )
    )
    cg.add(hub.add_cover(var))
