/// @file elero_packet.h
/// @brief Elero packet layout and framing for the CC1101 FIFO.
///
/// Quick Reference - TX Packet (30 bytes):
///   [0]=len [1]=cnt [2]=type [3-4]=type2,hop [5]=sys [6]=ch
///   [7-9]=src [10-12]=bwd [13-15]=fwd [16]=ndst [17-19]=dst
///   [20-21]=payload1,2 [22-29]=encrypted(crypto,cmd,pad,parity)
///
/// Quick Reference - Commands:
///   CHECK=0x00  STOP=0x10  UP=0x20  TILT=0x24  DOWN=0x40  INT=0x44

#pragma once

#include <cstdint>
#include <cstddef>
#include "cc1101.h"
#include "elero_protocol.h"

namespace esphome::elero::packet {

// ═══════════════════════════════════════════════════════════════════════════════
// PACKET SIZE LIMITS
// ═══════════════════════════════════════════════════════════════════════════════

constexpr uint8_t MIN_PACKET_SIZE = 4;        ///< Minimum valid packet length

// ═══════════════════════════════════════════════════════════════════════════════
// RSSI CALCULATION
// ═══════════════════════════════════════════════════════════════════════════════

constexpr int8_t RSSI_OFFSET = -74;           ///< CC1101 RSSI offset (dBm)
constexpr uint8_t RSSI_SIGN_BIT = 127;        ///< Two's complement threshold

// ═══════════════════════════════════════════════════════════════════════════════
// MESSAGE TYPE CONSTANTS
// ═══════════════════════════════════════════════════════════════════════════════

namespace msg_type {
constexpr uint8_t BUTTON = 0x44;              ///< Channel-addressed button
constexpr uint8_t COMMAND = 0x6a;             ///< Targeted command to blind
constexpr uint8_t COMMAND_ALT = 0x69;         ///< Alternate command format
constexpr uint8_t STATUS = 0xca;              ///< Status response from blind
constexpr uint8_t STATUS_ALT = 0xc9;          ///< Alternate status format
constexpr uint8_t SELECTOR_45 = 0x45;
constexpr uint8_t SELECTOR_70 = 0x70;
}  // namespace msg_type

// ═══════════════════════════════════════════════════════════════════════════════
// COMMAND BYTE CONSTANTS
// ═══════════════════════════════════════════════════════════════════════════════

namespace command {
constexpr uint8_t CHECK = 0x00;               ///< Explicit status request
constexpr uint8_t STOP = 0x10;                ///< Stop movement
constexpr uint8_t UP = 0x20;                  ///< Move up / open
constexpr uint8_t TILT = 0x24;                ///< Tilt position
constexpr uint8_t DOWN = 0x40;                ///< Move down / close
constexpr uint8_t INTERMEDIATE = 0x44;        ///< Move to intermediate position
constexpr uint8_t INVALID = 0xFF;             ///< Invalid/unknown command marker
}  // namespace command

// ═══════════════════════════════════════════════════════════════════════════════
// STATE BYTE CONSTANTS (from status packets)
// ═══════════════════════════════════════════════════════════════════════════════

namespace state {
constexpr uint8_t UNKNOWN = 0x00;
constexpr uint8_t TOP = 0x01;                 ///< Fully open position
constexpr uint8_t BOTTOM = 0x02;              ///< Fully closed position
constexpr uint8_t INTERMEDIATE = 0x03;        ///< Intermediate position
constexpr uint8_t TILT = 0x04;                ///< Tilted position
constexpr uint8_t BLOCKING = 0x05;            ///< Obstacle detected
constexpr uint8_t OVERHEATED = 0x06;          ///< Motor overheated
constexpr uint8_t TIMEOUT = 0x07;             ///< Communication timeout
constexpr uint8_t START_MOVING_UP = 0x08;     ///< Starting upward movement
constexpr uint8_t START_MOVING_DOWN = 0x09;   ///< Starting downward movement
constexpr uint8_t MOVING_UP = 0x0a;           ///< Currently moving up
constexpr uint8_t MOVING_DOWN = 0x0b;         ///< Currently moving down
constexpr uint8_t STOPPED = 0x0d;             ///< Stopped (after movement)
constexpr uint8_t TOP_TILT = 0x0e;            ///< Open + tilted
constexpr uint8_t BOTTOM_TILT = 0x0f;         ///< Closed + tilted / Light off
}  // namespace state

// ═══════════════════════════════════════════════════════════════════════════════
// DEFAULT VALUES
// ═══════════════════════════════════════════════════════════════════════════════

namespace defaults {
constexpr uint8_t HOP = 0x0a;                 ///< Default hop count
constexpr uint8_t TYPE2 = 0x00;               ///< Default secondary type
constexpr uint8_t PAYLOAD_1 = 0x00;           ///< Default payload byte 1
constexpr uint8_t PAYLOAD_2 = 0x04;           ///< Default payload byte 2
constexpr uint8_t SYS_ADDR = 0x01;            ///< System address (fixed)
constexpr uint8_t DEST_COUNT = 0x01;          ///< Single destination
}  // namespace defaults

// ═══════════════════════════════════════════════════════════════════════════════
// TIMING CONSTANTS (milliseconds)
// ═══════════════════════════════════════════════════════════════════════════════

namespace timing {
constexpr uint32_t TX_PENDING_TIMEOUT = 500;      ///< TX completion timeout
constexpr uint32_t PUBLISH_THROTTLE_MS = 1000;    ///< Throttle state publishes during movement
constexpr uint32_t MAX_BACKOFF_MS = 400;          ///< Maximum TX retry backoff delay
}  // namespace timing

// ═══════════════════════════════════════════════════════════════════════════════
// QUEUE/BUFFER LIMITS
// ═══════════════════════════════════════════════════════════════════════════════

namespace limits {
constexpr uint8_t SEND_RETRIES = 3;           ///< Max TX retry attempts
constexpr uint8_t CHECK_PACKETS = 1;          ///< One frame per explicit status request
constexpr uint8_t MAX_COMMAND_QUEUE = 10;     ///< Max commands per blind
constexpr uint8_t COUNTER_MAX = 255;          ///< Counter wrap-around value
}  // namespace limits

constexpr uint8_t next_counter(uint8_t current) {
  return current == limits::COUNTER_MAX ? 1 : current + 1;
}

// ═══════════════════════════════════════════════════════════════════════════════
// CHANNEL BUTTON PACKETS (0x44)
// ═══════════════════════════════════════════════════════════════════════════════

namespace button {
constexpr uint8_t PACKETS = 3;                    ///< 3 packets per button phase
constexpr uint32_t INTER_PACKET_MS = 10;          ///< Minimum quiet time after a frame
constexpr uint8_t MSG_LENGTH = 0x1B;              ///< Button packet length (27 bytes)
constexpr uint8_t TYPE2 = 0x10;                   ///< type2 for button packets
constexpr uint8_t HOP = 0x00;                     ///< hop count for button packets

// Target the median completion spacing of working Raffstore bursts (36-43 ms).
// Anchor each repeat to its actual start. A delayed frame must not cause catch-up TX.
struct Burst {
  static constexpr uint32_t PERIOD_MS = 38;
  uint8_t remaining{};
  uint32_t started_ms{};
  uint32_t delay_ms{};

  uint32_t wait_ms(uint32_t now) const {
    const uint32_t elapsed = now - started_ms;
    return elapsed < delay_ms ? delay_ms - elapsed : 0;
  }

  void finish_frame(bool success, uint32_t now) {
    if (!success || remaining <= 1) {
      remaining = 0;
      return;
    }
    --remaining;
    const uint32_t elapsed = now - started_ms;
    delay_ms = elapsed + INTER_PACKET_MS;
    if (delay_ms < PERIOD_MS) delay_ms = PERIOD_MS;
  }
};
}  // namespace button

// ═══════════════════════════════════════════════════════════════════════════════
// ENCRYPTION CONSTANTS
// ═══════════════════════════════════════════════════════════════════════════════

namespace crypto {
constexpr uint16_t MULT = 0x708f;             ///< Encryption multiplier
constexpr uint16_t MASK = 0xffff;             ///< 16-bit mask
}  // namespace crypto

// ─── Parse Result ───────────────────────────────────────────────────────────

/// Result of parsing an RF packet.
/// All fields are populated if valid==true, otherwise only reject_reason is set.
struct ParseResult {
  bool valid{false};
  static constexpr char BAD_CRC[] = "bad_crc";
  const char* reject_reason{nullptr};

  // Header fields
  uint8_t length{0};      ///< Packet length (from byte 0)
  uint8_t counter{0};     ///< Rolling counter
  uint8_t type{0};        ///< Message type (0x6a=command, 0xca=status)
  uint8_t type2{0};       ///< Secondary type byte
  uint8_t hop{0};         ///< Hop count
  uint8_t syst{0};        ///< System byte
  uint8_t channel{0};     ///< RF channel

  // Addresses (3 bytes each, big-endian)
  uint32_t src_addr{0};   ///< Source address
  uint32_t bwd_addr{0};   ///< Backward address
  uint32_t fwd_addr{0};   ///< Forward address
  uint32_t dst_addr{0};   ///< First destination address

  // Destination info
  uint8_t num_dests{0};   ///< Number of destinations
  uint8_t dests_len{0};   ///< Total bytes for destinations

  // RSSI/LQI (appended by CC1101)
  uint8_t rssi_raw{0};    ///< Raw RSSI byte
  float rssi{0.0f};       ///< Calculated RSSI in dBm
  uint8_t lqi{0};         ///< Link Quality Indicator
  uint8_t crc_ok{0};      ///< CRC status (1=OK)

  uint8_t prefix[2]{};    ///< Unencoded bytes following the destinations
  uint8_t payload[8]{};   ///< Decoded block only, excluding tail and radio status
  uint8_t command{0};     ///< Command byte (for command packets)
  uint8_t state{0};       ///< State byte (for status packets)
};

// ─── Helper Functions ───────────────────────────────────────────────────────

/// Extract 3-byte big-endian address from buffer.
/// @param p Pointer to first byte of address
/// @return 32-bit address value
inline uint32_t extract_addr(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 16) |
         (static_cast<uint32_t>(p[1]) << 8) |
         static_cast<uint32_t>(p[2]);
}

/// Calculate RSSI in dBm from raw CC1101 value.
/// @param raw Raw RSSI byte from CC1101 (two's complement encoded)
/// @return RSSI in dBm
inline float calc_rssi(uint8_t raw) {
  if (raw > RSSI_SIGN_BIT) {
    // Negative value (two's complement)
    return static_cast<float>(static_cast<int8_t>(raw)) / 2.0f + RSSI_OFFSET;
  } else {
    // Positive value
    return static_cast<float>(raw) / 2.0f + RSSI_OFFSET;
  }
}

/// Per matched remote/channel/destination. Copies can take different relay paths.
/// Keep the first arrival time so a repeat never extends the suppression window.
struct RecentCommand {
  bool repeated(uint32_t now, uint8_t type, uint8_t counter, uint8_t command) {
    if (type_ == type && counter_ == counter && command_ == command && now - first_ms_ < 500U)
      return true;
    first_ms_ = now;
    type_ = type;
    counter_ = counter;
    command_ = command;
    return false;
  }

 private:
  uint32_t first_ms_{};
  uint8_t type_{}, counter_{}, command_{};
};

/// Check if packet type is a command packet.
/// @param type Message type byte
/// @return true if command packet (0x6a or 0x69)
inline bool is_command_packet(uint8_t type) {
  return type == msg_type::COMMAND || type == msg_type::COMMAND_ALT;
}

/// Check if packet type is a status packet.
/// @param type Message type byte
/// @return true if status packet (0xca or 0xc9)
inline bool is_status_packet(uint8_t type) {
  return type == msg_type::STATUS || type == msg_type::STATUS_ALT;
}

inline uint8_t destination_width(uint8_t type) {
  if (is_command_packet(type) || is_status_packet(type)) return 3;
  if (type == msg_type::BUTTON || type == msg_type::SELECTOR_45 || type == msg_type::SELECTOR_70) return 1;
  return 0;
}

/// Check if packet type is a button packet.
/// @param type Message type byte
/// @return true if button packet (0x44)
inline bool is_button_packet(uint8_t type) {
  return type == msg_type::BUTTON;
}

// ─── Main Parse Function ────────────────────────────────────────────────────

/// Parse a raw RF packet from the CC1101 FIFO.
///
/// @param raw Pointer to raw packet data (from CC1101 FIFO)
/// @param raw_len Length of raw data in buffer
/// @return ParseResult with all fields populated if valid
ParseResult parse_packet(const uint8_t* raw, size_t raw_len);

// ═══════════════════════════════════════════════════════════════════════════════
// TX PACKET BUILDING
// ═══════════════════════════════════════════════════════════════════════════════

/// TX building constants
constexpr uint8_t TX_MSG_LENGTH = 0x1d;                  ///< Fixed message length (29 bytes)
constexpr uint16_t TX_CRYPTO_MULT = crypto::MULT;        ///< Encryption multiplier
constexpr uint16_t TX_CRYPTO_MASK = crypto::MASK;        ///< 16-bit mask

/// Packet header offsets (shared by TX and RX — bytes 0-16 are identical)
namespace pkt_offset {
constexpr size_t LENGTH = 0;        // Packet length byte (value excludes this byte)
constexpr size_t COUNTER = 1;       // Rolling counter
constexpr size_t TYPE = 2;          // Message type (0x6a=cmd, 0xca=status, etc.)
constexpr size_t TYPE2 = 3;         // Secondary type byte
constexpr size_t HOP = 4;           // Hop count
constexpr size_t SYS = 5;           // System address (always 0x01)
constexpr size_t CHANNEL = 6;       // RF channel
constexpr size_t SRC_ADDR = 7;      // Source address (3 bytes, big-endian)
constexpr size_t BWD_ADDR = 10;     // Backward address (3 bytes)
constexpr size_t FWD_ADDR = 13;     // Forward address (3 bytes)
constexpr size_t NUM_DESTS = 16;    // Number of destinations
constexpr size_t FIRST_DEST = 17;   // Start of destination address(es)
}  // namespace pkt_offset

/// Address size in bytes (big-endian 24-bit addresses)
constexpr size_t ADDR_SIZE = 3;
static_assert(pkt_offset::FIRST_DEST + ADDR_SIZE + 2 + sizeof(ParseResult::payload) == TX_MSG_LENGTH + 1);
static_assert(pkt_offset::FIRST_DEST + 1 + 2 + sizeof(ParseResult::payload) == button::MSG_LENGTH + 1);
static_assert(TX_MSG_LENGTH <= CC1101_MAX_BODY && button::MSG_LENGTH <= CC1101_MAX_BODY);

/// Use only with a parsed RX frame and its validated destination byte count.
/// A group retry may omit receivers that already responded.
inline bool command_targets(uint8_t type, const uint8_t *raw, size_t dests_len, uint32_t receiver) {
  if (!is_command_packet(type)) return false;
  for (size_t offset = 0; offset + ADDR_SIZE <= dests_len; offset += ADDR_SIZE) {
    if (extract_addr(raw + pkt_offset::FIRST_DEST + offset) == receiver) return true;
  }
  return false;
}

/// Total overhead beyond length field value for buffer validation:
/// 1 (length byte itself) + 2 (RSSI/LQI appended by CC1101) = 3
constexpr uint8_t PACKET_TOTAL_OVERHEAD = 1 + CC1101_APPEND_SIZE;

/// Decrypted payload offsets (after msg_decode)
/// Offsets within the 8-byte payload block after the address list and prefix.
/// Layout: [crypto_hi, crypto_lo, command, cmd2, 0, 0, state, parity]
/// Same layout for TX and RX — verified against eleropy, andyboeh, and pfriedrich84.
namespace payload_offset {
constexpr size_t CRYPTO_HIGH = 0;   // Crypto code high byte
constexpr size_t CRYPTO_LOW = 1;    // Crypto code low byte
constexpr size_t COMMAND = 2;       // Command byte (for 0x6A/0x69 packets)
constexpr size_t STATE = 6;         // State byte (for 0xCA/0xC9 packets, from blinds)
}  // namespace payload_offset

/// Parameters for building a TX packet.
struct TxParams {
  uint8_t counter{1};                       ///< Rolling message counter
  uint32_t dst_addr{0};                     ///< Destination address (blind)
  uint32_t src_addr{0};                     ///< Source address (emulated remote)
  uint8_t channel{0};                       ///< RF channel
  uint8_t type{msg_type::COMMAND};          ///< Message type
  uint8_t type2{defaults::TYPE2};           ///< Secondary type byte
  uint8_t hop{defaults::HOP};               ///< Hop count
  uint8_t command{command::CHECK};          ///< Command byte
  uint8_t payload_1{defaults::PAYLOAD_1};   ///< Payload byte at offset 20
  uint8_t payload_2{defaults::PAYLOAD_2};   ///< Payload byte at offset 21
  bool diagnostic{false};  ///< Mode gate only, never serialized.
};

/// Write a 24-bit address in big-endian format.
/// @param buf Destination buffer (3 bytes)
/// @param addr 24-bit address value
inline void write_addr(uint8_t* buf, uint32_t addr) {
  buf[0] = (addr >> 16) & 0xFF;
  buf[1] = (addr >> 8) & 0xFF;
  buf[2] = addr & 0xFF;
}

/// Calculate the rolling code XOR bytes from the counter.
/// @param counter Rolling message counter
/// @return 16-bit code (high byte first)
inline uint16_t calc_crypto_code(uint8_t counter) {
  return (0x0000 - (static_cast<uint32_t>(counter) * TX_CRYPTO_MULT)) & TX_CRYPTO_MASK;
}

/// Build a TX packet from command parameters.
///
/// @param params Command parameters
/// Returns 28 bytes for a channel button or 30 bytes for a targeted command.
size_t build_tx_packet(const TxParams& params, uint8_t* out_buf);

}  // namespace esphome::elero::packet
