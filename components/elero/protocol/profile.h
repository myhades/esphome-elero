#pragma once

#include "packet.h"

namespace esphome::elero {

/// Only received frames can provide motor state or observed commands.
struct RfPacketInfo {
  int32_t offset_hz{INT32_MIN};  ///< Optional estimate at RX sync
  uint32_t timestamp_ms;
  uint32_t src;  ///< Source address (remote for commands, blind for status)
  uint32_t dst;  ///< First destination only (diagnostics)
  uint8_t channel;
  uint8_t type;     ///< Message type byte (0x6a=command, 0xca=status, etc.)
  uint8_t type2;    ///< Secondary type byte
  uint8_t command;  ///< Command byte (for command packets)
  uint8_t state;    ///< State byte (for status packets)
  uint8_t cnt;      ///< Rolling counter value from packet
  float rssi;
  uint8_t lqi;  ///< Link Quality Indicator (0-127)
  bool crc_ok;  ///< CRC status from CC1101 appended byte
  uint8_t hop;
  uint8_t dests_len;  ///< Validated RX destination bytes in raw
  uint8_t raw_len;
  uint8_t raw[CC1101_FIFO_LENGTH];
};

struct RfAction {
  uint8_t command{}, type{}, type2{}, hop{}, payload_1{}, payload_2{};
  bool use_status_address{};
  uint8_t packets{1};
};

struct RfProfile {
  uint32_t status_address{}, command_address{}, remote_address{};
  uint8_t channel{};
  bool supports_tilt{};
  RfAction up, down, stop, check, tilt_up, tilt_down;

  packet::TxParams encode(const RfAction &action) const {
    return {1,
            action.use_status_address ? status_address : command_address,
            remote_address,
            channel,
            action.type,
            action.type2,
            action.hop,
            action.command,
            action.payload_1,
            action.payload_2};
  }

  // Match the responding motor even when a command was sent to several receivers.
  uint8_t observed_command(const RfPacketInfo &frame) const {
    using namespace packet;
    if (frame.src != remote_address || frame.channel != channel ||
        !command_targets(frame.type, frame.raw, frame.dests_len, status_address))
      return command::INVALID;
    if (frame.command == up.command)
      return command::UP;
    if (frame.command == down.command)
      return command::DOWN;
    if (frame.command == stop.command)
      return command::STOP;
    if (supports_tilt && (frame.command == tilt_up.command || frame.command == tilt_down.command))
      return command::TILT;
    return command::INVALID;
  }
};

}  // namespace esphome::elero
