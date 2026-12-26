/// @file elero_packet.cpp
/// @brief Implementation of packet parsing functions.

#include "elero_packet.h"
#include <cstring>

namespace esphome::elero::packet {

ParseResult parse_packet(const uint8_t *raw, size_t raw_len) {
  ParseResult r;

  // Basic sanity checks
  if (raw == nullptr || raw_len < MIN_PACKET_SIZE) {
    r.reject_reason = "too_short";
    return r;
  }

  r.length = raw[pkt_offset::LENGTH];

  // Check packet length against maximum
  if (r.length > CC1101_MAX_BODY) {
    r.reject_reason = "too_long";
    return r;
  }

  // Check we have enough data for header (need at least FIRST_DEST bytes for basic header)
  if (raw_len != r.length + PACKET_TOTAL_OVERHEAD || r.length + 1U < pkt_offset::FIRST_DEST) {
    r.reject_reason = "invalid_length";
    return r;
  }

  // Extract header fields
  r.counter = raw[pkt_offset::COUNTER];
  r.type = raw[pkt_offset::TYPE];
  r.type2 = raw[pkt_offset::TYPE2];
  r.hop = raw[pkt_offset::HOP];
  r.syst = raw[pkt_offset::SYS];
  r.channel = raw[pkt_offset::CHANNEL];

  // Extract addresses
  r.src_addr = extract_addr(&raw[pkt_offset::SRC_ADDR]);
  r.bwd_addr = extract_addr(&raw[pkt_offset::BWD_ADDR]);
  r.fwd_addr = extract_addr(&raw[pkt_offset::FWD_ADDR]);

  // Destination count
  r.num_dests = raw[pkt_offset::NUM_DESTS];

  const uint8_t width = destination_width(r.type);
  if (!width) {
    r.reject_reason = "unsupported_type";
    return r;
  }

  // Keep the arithmetic wide until the entire block fits in the declared
  // body. Optional trailing data belongs to the raw frame, never to the block.
  const size_t prefix = pkt_offset::FIRST_DEST + size_t(r.num_dests) * width;
  const size_t block = prefix + sizeof(r.prefix);
  if (block + sizeof(r.payload) > r.length + 1U) {
    r.reject_reason = "dests_len_too_long";
    return r;
  }
  r.dests_len = r.num_dests * width;
  if (r.num_dests) {
    const auto *first = raw + pkt_offset::FIRST_DEST;
    r.dst_addr = width == ADDR_SIZE ? extract_addr(first) : *first;
  }

  // Extract RSSI and LQI (appended by CC1101 after packet data)
  r.rssi_raw = raw[r.length + 1];  // +1 because length byte is at [0]
  r.rssi = calc_rssi(r.rssi_raw);
  r.lqi = raw[r.length + CC1101_APPEND_SIZE] & cc1101_status::LQI_MASK;
  r.crc_ok = (raw[r.length + CC1101_APPEND_SIZE] & cc1101_status::CRC_OK_BIT) ? 1 : 0;

  if (!r.crc_ok) {
    r.reject_reason = ParseResult::BAD_CRC;
    return r;
  }

  memcpy(r.prefix, raw + prefix, sizeof(r.prefix));
  memcpy(r.payload, raw + block, sizeof(r.payload));
  protocol::msg_decode(r.payload);
  if (is_command_packet(r.type) || is_button_packet(r.type)) {
    r.command = r.payload[payload_offset::COMMAND];
  } else if (is_status_packet(r.type)) {
    r.state = r.payload[payload_offset::STATE];
  }

  r.valid = true;
  return r;
}

size_t build_tx_packet(const TxParams &params, uint8_t *out_buf) {
  const bool channel_button = params.type == msg_type::BUTTON;
  const uint8_t length = channel_button ? button::MSG_LENGTH : TX_MSG_LENGTH;
  memset(out_buf, 0, length + 1);
  out_buf[pkt_offset::LENGTH] = length;
  out_buf[pkt_offset::COUNTER] = params.counter;
  out_buf[pkt_offset::TYPE] = params.type;
  out_buf[pkt_offset::TYPE2] = params.type2;
  out_buf[pkt_offset::HOP] = params.hop;
  out_buf[pkt_offset::SYS] = defaults::SYS_ADDR;
  out_buf[pkt_offset::CHANNEL] = params.channel;
  write_addr(&out_buf[pkt_offset::SRC_ADDR], params.src_addr);
  write_addr(&out_buf[pkt_offset::BWD_ADDR], params.src_addr);
  write_addr(&out_buf[pkt_offset::FWD_ADDR], params.src_addr);
  out_buf[pkt_offset::NUM_DESTS] = defaults::DEST_COUNT;

  // A button addresses one channel. Targeted commands address one receiver.
  auto *dest = out_buf + pkt_offset::FIRST_DEST;
  if (channel_button)
    dest[0] = params.channel;
  else
    write_addr(dest, params.dst_addr);
  auto *prefix = dest + (channel_button ? 1 : ADDR_SIZE);
  prefix[0] = channel_button ? 0x00 : params.payload_1;
  prefix[1] = channel_button ? 0x03 : params.payload_2;

  uint8_t *enc = prefix + 2;
  uint16_t code = calc_crypto_code(params.counter);
  enc[payload_offset::CRYPTO_HIGH] = (code >> 8) & 0xFF;
  enc[payload_offset::CRYPTO_LOW] = code & 0xFF;
  enc[payload_offset::COMMAND] = params.command;
  protocol::msg_encode(enc);
  return length + 1;
}

}  // namespace esphome::elero::packet
