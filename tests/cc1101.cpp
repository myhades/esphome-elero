#include "driver/cc1101_driver.h"
#include <cassert>

using namespace esphome;
using namespace esphome::elero;
using Health = RadioHealth;

struct Fixture : CC1101Driver {
  std::atomic<bool> ready{false}, done{false};
  InternalGPIOPin pin, clk, si, miso;
  uint8_t buf[65]{};

  Fixture(uint8_t bytes, bool high) {
    now_ms = 10000;
    so = &miso;
    prepare_spi(&clk, &si, &miso);
    set_irq_flags(&ready, &done);
    set_irq_pin(&pin);
    reg[CC1101_IOCFG0] = 0x06;
    reg[CC1101_MARCSTATE] = CC1101_MARCSTATE_RX;
    reg[CC1101_RXBYTES] = bytes;
    pin.high = high;
    reg[CC1101_PKTSTATUS] = high;
  }

  Health tick(uint32_t delta = 0) {
    now_ms += delta;
    return check_health();
  }
};

void test_frames();

int main() {
  test_frames();
  {
    // The CC1101 alone reset between two watchdog deadlines.
    Fixture f(0, false);
    f.set_freq0(0xc0);
    assert(f.init());
    f.commands.clear();
    f.reg[CC1101_MARCSTATE] = CC1101_MARCSTATE_IDLE;
    f.reg[CC1101_IOCFG0] = 0x3f;
    f.reg[CC1101_FREQ0] = 0;
    uint8_t frame[28] = {27};
    assert(!f.load_and_transmit(frame, sizeof frame));
    for (auto cmd : f.commands) assert(cmd != CC1101_STX);
    assert(!f.failed() && f.reg[CC1101_FREQ0] == 0xc0 && f.reg[CC1101_IOCFG0] == 6);
    assert(f.mode() == RadioMode::RX && f.reg[CC1101_MARCSTATE] == CC1101_MARCSTATE_RX);
  }
  {
    Fixture f(0, false);
    uint8_t frame[28] = {27};
    f.short_write = true;
    assert(!f.load_and_transmit(frame, sizeof frame));
    for (auto cmd : f.commands) assert(cmd != CC1101_STX);
    assert(!f.failed() && f.reg[CC1101_TXBYTES] == 0 && f.mode() == RadioMode::RX);
    f.short_write = false;
    f.reject_stx = true;
    assert(!f.load_and_transmit(frame, sizeof frame));
    assert(!f.failed() && f.reg[CC1101_TXBYTES] == 0 && f.mode() == RadioMode::RX);
  }
  {
    // A previous IRQ can wake the task while another packet is in flight.
    Fixture f(29, true);
    f.end_rx_during_count = &f.ready;
    assert(f.read_fifo(f.buf, sizeof f.buf) == 0 && f.read_bursts == 0);
    assert(f.count_reads == 0);
    // An EOP between sampling RXBYTES and reading the FIFO invalidates
    // the count, even if the pin is already low again.
    f.pin.high = false;
    assert(f.read_fifo(f.buf, sizeof f.buf) == 0 && f.has_data() && f.read_bursts == 0);
    assert(f.read_fifo(f.buf, sizeof f.buf) == 32 && !f.has_data());
  }
  {
    // An urgent TX interrupting a wedged RX must not leave a partial frame
    // at the front of the FIFO for the motor's next response.
    Fixture f(65, true);
    uint8_t frame[28] = {27};
    assert(f.defer_tx(now_ms) && !f.defer_tx(now_ms + 8));
    assert(f.load_and_transmit(frame, sizeof frame));
    assert(f.reg[CC1101_RXBYTES] == 0);
  }
  {
    Fixture f(0, true);
    int32_t hz = INT32_MIN;
    f.reg[CC1101_FREQEST] = 0xff; // -1 step is a valid sample, distinct from a bus error.
    f.read_rx_offset(hz);
    assert(hz == -1586);
    f.reg[CC1101_FREQEST] = 8;
    f.read_rx_offset(hz);
    assert(hz == 12695);
    hz = INT32_MIN;
    f.unstable = true;
    f.read_rx_offset(hz);
    assert(hz == INT32_MIN);
    f.unstable = false;
    f.pin.high = false;
    f.read_rx_offset(hz);
    assert(hz == INT32_MIN && f.read_bursts == 6);
    f.pin.high = true;
    f.ready = true;
    f.read_rx_offset(hz);
    assert(hz == INT32_MIN && f.read_bursts == 6);
    f.ready = false;
    f.miso.high = true;
    f.read_rx_offset(hz);
    assert(hz == INT32_MIN && !f.selected);
  }
  for (uint32_t start : {10000u, 0xfffffffcu}) {
    Fixture f(0, true);
    assert(f.defer_tx(start) && f.defer_tx(start + 7));
    assert(!f.defer_tx(start + 8));  // bounded even without a falling edge
    f.pin.high = false;
    f.ready = true;
    assert(f.defer_tx(start + 9));
    f.ready = false;
    assert(!f.defer_tx(start + 10));
    assert(f.commands.empty());
  }
  {
    Fixture f(0, false);
    uint8_t frame[28] = {27};
    assert(!f.load_and_transmit(frame, sizeof(frame) - 1) && f.commands.empty());
    assert(f.load_and_transmit(frame, sizeof(frame)) && f.write_bursts == 1);
    assert(f.poll_tx() == TxPollResult::PENDING);
    f.done = true;
    f.reg[CC1101_MARCSTATE] = CC1101_MARCSTATE_TXRX_SWITCH;
    assert(f.poll_tx() == TxPollResult::PENDING);
    assert(f.poll_tx() == TxPollResult::PENDING);
    f.reg[CC1101_MARCSTATE] = CC1101_MARCSTATE_RX;
    f.reg[CC1101_RXBYTES] = 32;
    assert(f.poll_tx() == TxPollResult::SUCCESS && f.has_data());
    assert(f.read_fifo(f.buf, sizeof f.buf) == 32 && f.read_bursts == 1);
    assert((f.commands == std::vector<uint8_t>{CC1101_SIDLE, CC1101_SFTX, CC1101_STX}));
  }
  {
    elapsed_us = 0;
    Fixture f(0, false);
    assert((f.cs.levels == std::vector<bool>{true, true, false, true}));
    assert((f.clk.levels == std::vector<bool>{true, false}));
    assert(!f.si.high && elapsed_us >= 80);
    f.miso.busy_reads = 3;
    f.busy_after_reset = 5;
    assert(f.init() && !f.selected && !f.miso.busy_reads);
    assert((f.commands == std::vector<uint8_t>{CC1101_SRES, CC1101_SRX}));
    assert(f.reg[CC1101_PKTCTRL1] == 0x84 && f.reg[CC1101_PKTCTRL0] == 0x45);
    assert(f.reg[CC1101_PKTLEN] <= 61 && f.reg[CC1101_MCSM1] == 0x3f);
    assert(f.reg[CC1101_IOCFG0] == 6 && f.reg[CC1101_MARCSTATE] == CC1101_MARCSTATE_RX);
    assert(f.reg[CC1101_FOCCFG] == 0x1e && f.reg[CC1101_FSCTRL0] == 0);
    assert(f.reg[CC1101_BSCFG] == 0x1c && f.reg[CC1101_MDMCFG4] == 0x7b && f.reg[CC1101_MDMCFG3] == 0x83);
    assert(f.reg[CC1101_FREQ2] == 0x21 && f.reg[CC1101_FREQ1] == 0x71 && f.reg[CC1101_FREQ0] == 0x7a);
    f.miso.high = true;
    assert(!f.tx_prepare_for_fsm() && !f.selected && f.commands.size() == 2);
    f.miso.high = false;
    f.set_frequency_regs(0x21, 0x71, 0x7a);
    assert(!f.failed() && f.reg[CC1101_MARCSTATE] == CC1101_MARCSTATE_RX);
  }
  for (int fault = 0; fault < 5; ++fault) {
    Fixture f(0, false);
    f.miso.high = fault == 0;
    f.busy_after_reset = fault == 1 ? 2000 : 0;
    f.fail_sres = fault == 2;
    f.bad_pa = fault == 3;
    f.fail_rx = fault == 4;
    assert(!f.init() && !f.selected);
    if (fault == 0) assert(f.commands.empty());
    if (fault == 1) assert(f.commands.size() == 1);
  }
  {
    Fixture f(0, false);
    assert(f.tick() == Health::OK);
    assert(f.next_health_ms(now_ms) == 10000);
    // Earlier wakeups (e.g. task watchdog feeds) must not slide the deadline.
    for (uint32_t left : {7500u, 5000u, 2500u}) {
      assert(f.tick(2500) == Health::OK);
      assert(f.next_health_ms(now_ms) == left);
    }
    f.reg[CC1101_RXBYTES] = 33;
    assert(f.tick(2499) == Health::OK && !f.ready);
    assert(f.next_health_ms(now_ms) == 1);
    assert(f.tick(1) == Health::OK && f.ready);
    assert(f.next_health_ms(now_ms) == 10000);
  }
  {
    Fixture f(0, false);
    f.reg[CC1101_FSCAL1] = 0x3f;
    assert(f.tick(10000) == Health::STUCK);
    f.reg[CC1101_FSCAL1] = 0x22;
    f.recover();
    assert((f.commands == std::vector<uint8_t>{CC1101_SIDLE, CC1101_SRX}));
    assert(f.tick(10000) == Health::OK);
  }
  // SWRZ020E: 66 and 67 incoming bytes produce the same observable registers.
  for (uint32_t start : {10000u, 0xfffffff0u}) {
    Fixture f(0x41, true);
    now_ms = start;
    assert(f.tick() == Health::OK && !f.ready);
    assert(f.next_health_ms(now_ms) == 50);
    assert(f.tick(49) == Health::OK && f.commands.empty());
    assert(f.next_health_ms(now_ms) == 1);
    assert(f.tick(1) == Health::FIFO_OVERFLOW);
    f.recover();
    assert((f.commands == std::vector<uint8_t>{CC1101_SIDLE, CC1101_SFRX, CC1101_SRX}));
    assert(f.overflow_count() == 1 && f.watchdog_count() == 1);
    f.pin.high = false;
    f.reg[CC1101_PKTSTATUS] = 0;
    assert(f.tick(10000) == Health::OK && !f.ready);
    f.reg[CC1101_RXBYTES] = 33;
    assert(f.tick(10000) == Health::OK && f.has_data());
    assert(f.read_fifo(f.buf, sizeof f.buf) == 33);
    assert(f.commands.size() == 3);
  }
  for (size_t count = 0; count <= 65; ++count) {
    Fixture f(count, false);
    assert(f.tick() == Health::OK && f.has_data() == (count > 0));
    assert(f.read_fifo(f.buf, sizeof f.buf) == count);
    assert(f.commands.empty());
  }
  {
    Fixture f(33, true);
    assert(f.read_fifo(f.buf, sizeof f.buf) == 0);
    assert(f.tick() == Health::OK);
    f.reg[CC1101_RXBYTES] = 42;
    assert(f.tick(50) == Health::OK);
    f.pin.high = false;
    f.reg[CC1101_PKTSTATUS] = 0;
    assert(f.tick(1) == Health::OK && f.ready && f.commands.empty());
  }
  {
    // An IRQ between two similar packets breaks the continuous-high interval.
    Fixture f(33, true);
    assert(f.tick() == Health::OK);
    now_ms += 49;
    assert(f.read_fifo(f.buf, sizeof f.buf) == 0);
    assert(f.tick(1) == Health::OK && f.commands.empty());
    assert(f.tick(50) == Health::STUCK);
    f.recover();
    assert(f.watchdog_count() == 1 && f.overflow_count() == 0);
  }
  {
    Fixture f(0, false);
    f.reg[CC1101_MARCSTATE] = CC1101_MARCSTATE_RXFIFO_OFLOW;
    assert(f.tick() == Health::FIFO_OVERFLOW);
    f.recover();
    assert(f.watchdog_count() == 1 && f.overflow_count() == 1);
  }
  {
    Fixture f(0, false);
    assert(f.init());
    f.commands.clear();
    f.reg[CC1101_MARCSTATE] = CC1101_MARCSTATE_IDLE;
    assert(f.tick() == Health::STUCK);
    f.recover();
    assert(f.commands == std::vector<uint8_t>{CC1101_SRX});
    assert(f.watchdog_count() == 1);
  }
  {
    Fixture f(0, false);
    f.set_freq0(0xc0);
    assert(f.init());
    f.reg[CC1101_MARCSTATE] = CC1101_MARCSTATE_IDLE;
    f.reg[CC1101_IOCFG0] = 0x3f;
    f.reg[CC1101_FREQ0] = 0;
    assert(f.tick() == Health::STUCK);
    f.recover();
    assert(!f.failed() && f.reg[CC1101_IOCFG0] == 6 && f.reg[CC1101_FREQ0] == 0xc0);
    assert(f.reg[CC1101_MARCSTATE] == CC1101_MARCSTATE_RX);
  }
  for (int failure = 0; failure < 4; ++failure) {
    Fixture f(0xc1, false);
    f.fail_idle = failure == 1;
    f.fail_flush = failure == 2;
    f.fail_rx = failure == 3;
    assert(f.tick() == Health::FIFO_OVERFLOW);
    f.recover();
    assert(f.watchdog_count() == (failure == 0));
    assert(f.failed() == f.fail_rx);
    if (!f.failed()) assert(f.reg[CC1101_MARCSTATE] == CC1101_MARCSTATE_RX && f.reg[CC1101_RXBYTES] == 0);
  }
  for (unsigned misses : {1u, 2u, 3u}) {
    Fixture f(0, false);
    f.failed_calibrations = misses;
    assert(f.init() == (misses < 3));
    assert(f.commands.size() <= 6);
  }
  for (uint8_t remaining : {0, 12}) {
    Fixture f(0, false);
    uint8_t frame[28] = {27};
    assert(f.load_and_transmit(frame, sizeof frame));
    f.reg[CC1101_TXBYTES] = remaining;
    f.done = true;  // Late edge while TX is still on air.
    assert(f.poll_tx() == TxPollResult::PENDING);
    assert(f.mode() == RadioMode::TX && f.reg[CC1101_MARCSTATE] == CC1101_MARCSTATE_TX);
    f.reg[CC1101_TXBYTES] = 0;
    f.reg[CC1101_MARCSTATE] = CC1101_MARCSTATE_RX;
    assert(f.poll_tx() == TxPollResult::SUCCESS && f.recover_count() == 0);
  }
  {
    Fixture f(0, false);
    uint8_t frame[28] = {27};
    assert(f.load_and_transmit(frame, sizeof frame));
    f.reg[CC1101_TXBYTES] = 12;
    f.done = true;
    assert(f.poll_tx() == TxPollResult::PENDING);
    now_ms += 51;
    assert(f.poll_tx() == TxPollResult::FAILED && f.recover_count() == 1);
    assert(!f.failed() && f.reg[CC1101_MARCSTATE] == CC1101_MARCSTATE_RX);
  }
  for (bool irq : {false, true}) {
    for (auto calibration : {0x22, 0x3f, 0xff}) {
      Fixture f(0, false);
      uint8_t frame[28] = {27};
      assert(f.load_and_transmit(frame, sizeof frame));
      f.reg[CC1101_MARCSTATE] = CC1101_MARCSTATE_RX;
      f.reg[CC1101_FSCAL1] = calibration;
      f.done = irq;
      assert(f.poll_tx() == (calibration == 0x22 ? TxPollResult::SUCCESS : TxPollResult::FAILED));
      assert(!f.failed() && f.mode() == RadioMode::RX && f.reg[CC1101_FSCAL1] == 0x22);
    }
  }
  for (bool lost_bus : {false, true}) {
    Fixture f(0, false);
    uint8_t frame[28] = {27};
    f.fail_idle = true;
    f.miso.high = lost_bus;
    assert(!f.load_and_transmit(frame, sizeof frame));
    assert(f.failed() == lost_bus && f.next_health_ms(now_ms) == 10000);
    f.fail_idle = f.miso.high = false;
    if (lost_bus) {
      assert(!f.load_and_transmit(frame, sizeof frame));
      now_ms += 10000;
      f.recover();
    }
    assert(!f.failed() && f.mode() == RadioMode::RX && f.reg[CC1101_MARCSTATE] == CC1101_MARCSTATE_RX);
    assert(f.tick(10000) == Health::OK && f.next_health_ms(now_ms) != 0);
  }
  {
    Fixture f(0, false);
    f.reg[CC1101_MARCSTATE] = CC1101_MARCSTATE_FS_LOCK;
    assert(f.tick() == Health::OK && f.commands.empty());
    assert(f.tick(10000) == Health::STUCK);
    f.recover();
    assert(!f.failed() && f.reg[CC1101_MARCSTATE] == CC1101_MARCSTATE_RX);
  }
  for (auto bytes : {0xff, 66, 65}) {
    Fixture f(bytes, true);
    f.unstable = bytes == 65;
    assert(f.tick() == Health::OK && f.tick(50) == Health::OK);
    assert(!f.ready && f.commands.empty());
  }
  {
    Fixture f(65, true);
    f.reg[CC1101_PKTSTATUS] = 0;
    assert(f.tick() == Health::OK && f.tick(50) == Health::OK);
    assert(f.commands.empty());
    assert(f.tick(9950) == Health::STUCK);
    f.recover();
    assert(f.reg[CC1101_RXBYTES] == 0 && !f.failed());
  }
  {
    Fixture f(0xc1, false);
    f.tx_set_mode_for_fsm(RadioMode::TX);
    assert(f.tick() == Health::OK && f.commands.empty());
    assert(f.tx_wait_done_for_fsm() == Cc1101TxPhaseResult::Succeeded);
    f.done = true;
    assert(f.tx_wait_done_for_fsm() == Cc1101TxPhaseResult::Succeeded);
    f.reg[CC1101_TXBYTES] = 0x80;
    assert(f.tx_wait_done_for_fsm() == Cc1101TxPhaseResult::Failed);
  }
}
