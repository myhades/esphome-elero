#pragma once

#include <cstdint>

namespace esphome::elero {

constexpr uint8_t CC1101_FIFO_LENGTH = 64;
constexpr uint8_t CC1101_MAX_BODY = 60;
constexpr uint8_t CC1101_APPEND_SIZE = 2;
static_assert(1 + CC1101_MAX_BODY + CC1101_APPEND_SIZE <= CC1101_FIFO_LENGTH);

// Variable-length FIFO format with APPEND_STATUS enabled. Only the receiver
// sees the two trailing bytes. Neither is included in the length byte.
struct CC1101RxStatus {
  float rssi;
  uint8_t lqi;
  bool crc_ok;

  static constexpr CC1101RxStatus decode(uint8_t raw_rssi, uint8_t quality) {
    const int signed_rssi = raw_rssi < 128 ? raw_rssi : raw_rssi - 256;
    return {signed_rssi / 2.0f - 74.0f, static_cast<uint8_t>(quality & 0x7f), (quality & 0x80) != 0};
  }
};

}  // namespace esphome::elero
