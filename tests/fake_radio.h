#pragma once
#include "cc1101.h"
#include <cassert>
#include <vector>

#define ESP_LOGCONFIG(...)
#define ESP_LOGD(...)
#define ESP_LOGI(...)
#define ESP_LOGVV(...)
#define ESP_LOGE(...)
#define ESP_LOGW(...)

namespace esphome {
inline uint32_t now_ms;
inline uint32_t millis() { return now_ms; }
inline void delay(int) {}
inline void esp_rom_delay_us(int) {}
inline void delay_microseconds_safe(int) {}

struct InternalGPIOPin {
  bool high = false;
  bool digital_read() { return high; }
};

namespace spi {
using namespace elero;
enum { BIT_ORDER_MSB_FIRST, CLOCK_POLARITY_LOW, CLOCK_PHASE_LEADING, DATA_RATE_2MHZ };
template<int...> struct SPIDevice {
  uint8_t reg[64]{}, address{};
  bool fail_idle{}, fail_rx{}, fail_flush{}, unstable{};
  std::vector<uint8_t> commands;
  void spi_setup() {}
  void enable() {}
  void disable() {}
  void write_byte(uint8_t value) { address = value & 0x3f; }
  uint8_t read_byte() {
    if (unstable && address == CC1101_RXBYTES) return reg[address] ^= 1;
    if (address == CC1101_RXFIFO) {
      assert(reg[CC1101_RXBYTES] > 0);
      return reg[CC1101_RXBYTES]--;
    }
    return reg[address];
  }
  uint8_t transfer_byte(uint8_t cmd) {
    if (cmd & 0x80) {
      write_byte(cmd);
      return 0;
    }
    commands.push_back(cmd);
    if (cmd == CC1101_SIDLE && !fail_idle) reg[CC1101_MARCSTATE] = CC1101_MARCSTATE_IDLE;
    if (cmd == CC1101_SFRX) {
      assert(reg[CC1101_MARCSTATE] == CC1101_MARCSTATE_IDLE);
      if (!fail_flush) reg[CC1101_RXBYTES] = 0;
    }
    if (cmd == CC1101_SRX && !fail_rx) reg[CC1101_MARCSTATE] = CC1101_MARCSTATE_RX;
    return 0;
  }
};
}  // namespace spi
}  // namespace esphome
