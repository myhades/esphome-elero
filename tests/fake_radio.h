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
inline uint32_t elapsed_us;
inline void esp_rom_delay_us(int us) { elapsed_us += us; }
inline void delay_microseconds_safe(int) {}

struct InternalGPIOPin {
  bool high = false;
  unsigned busy_reads{};
  std::vector<bool> levels;
  void setup() {}
  void digital_write(bool value) { levels.push_back(value); high = value; }
  bool digital_read() {
    if (busy_reads) { --busy_reads; return true; }
    return high;
  }
};

namespace spi {
using namespace elero;
enum { BIT_ORDER_MSB_FIRST, CLOCK_POLARITY_LOW, CLOCK_PHASE_LEADING, DATA_RATE_2MHZ };
template<int...> struct SPIDevice {
  InternalGPIOPin cs, *cs_{&cs}, *so{};
  uint8_t reg[64]{}, address{}, pa[8]{}, pos{};
  bool fail_sres{}, bad_pa{}, selected{}, writing{};
  unsigned busy_after_reset{};
  bool fail_idle{}, fail_rx{}, fail_flush{}, unstable{};
  std::vector<uint8_t> commands;
  void spi_setup() {}
  void enable() { assert(!selected); selected = true; pos = 0; writing = false; }
  void disable() { assert(selected); selected = false; }
  void write_byte(uint8_t value) {
    assert(selected);
    if (!writing) address = value & 0x3f;
    else if (address == CC1101_PATABLE) pa[pos++] = value;
    else reg[address] = value;
  }
  uint8_t read_byte() {
    assert(selected);
    if (address == CC1101_PATABLE) return bad_pa ? 0 : pa[pos++];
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
    if (cmd < CC1101_SRES || (cmd & 0x40)) {
      address = cmd & 0x3f;
      writing = true;
      return 0;
    }
    assert(selected);
    commands.push_back(cmd);
    if (cmd == CC1101_SRES && !fail_sres) {
      reg[CC1101_IOCFG0] = 0x3f;
      reg[CC1101_MARCSTATE] = CC1101_MARCSTATE_IDLE;
      reg[CC1101_VERSION] = 0x14;
      so->busy_reads = busy_after_reset;
    }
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
