#include "cc1101_driver.h"
#include "esphome/core/log.h"
#include "esphome/core/helpers.h"
#include <cstring>

#ifdef USE_ESP32
#include <esp_timer.h>
#include <esp_system.h>
#include <driver/gpio.h>
#endif

namespace esphome {
namespace elero {

static const char *const TAG = "elero.cc1101";

// SWRS061I, section 12. The radio crystal determines the on-air bit rate,
// independently of ESP CPU frequency, SPI clock and FreeRTOS ticks.
namespace {
constexpr uint32_t XTAL_HZ = 26000000;
constexpr uint8_t GDO_PACKET = 0x06;  // Sync to end of packet, reset default is 0x3f.
constexpr uint8_t SYNC1 = 0xD3, SYNC0 = 0x91;
constexpr uint8_t MDMCFG2 = 0x13;  // GFSK, 30/32 sync bits
constexpr uint8_t MDMCFG1 = 0x52;  // 12-byte TX preamble
// SWRS061I 15.3.3: CRC_AUTOFLUSH discards the entire FIFO, including a
// previous good packet in continuous RX. Check each appended CRC_OK instead.
constexpr uint8_t PKTCTRL1 = 0x84; // PQT=4, append status
// This motor repeatedly reached +18 FREQEST steps at the BW/8 limit.
// Give RX tracking BW/4 headroom without changing the RF center or TX.
constexpr uint8_t FOCCFG = 0x1E;
// Keep symbol timing recovery but disable data-rate offset tracking (BS_LIMIT=0).
// The wide +/-12.5% setting lost motor replies at the same fixed 76.8 kBaud.
constexpr uint8_t BSCFG = 0x1C;
constexpr uint8_t MDMCFG4 = 0x7B;
constexpr uint8_t MDMCFG3 = 0x83;
constexpr uint32_t BIT_RATE = (uint64_t(XTAL_HZ) * (256 + MDMCFG3) << (MDMCFG4 & 0x0f)) >> 28;
constexpr uint32_t RADIO_WATCHDOG_INTERVAL = 10000;
// GDO0 rises after sync. Allow length + body + CRC, rounded up, plus one ms
// for millis() quantization. A missing falling edge must never starve STOP.
constexpr uint32_t RX_WAIT_MS = ((1 + CC1101_MAX_BODY + 2) * 8000U + BIT_RATE - 1) / BIT_RATE + 1;
}  // namespace

CC1101Driver::CC1101Driver() : tx_fsm_(*this) {}

// ─── SpiTransaction RAII Implementation ───────────────────────────────────
SpiTransaction::SpiTransaction(CC1101Driver *driver) : driver_(driver) {
  driver_->enable();
  ready_ = driver_->wait_ready_();
}

SpiTransaction::~SpiTransaction() {
  driver_->disable();
}

// ─── Radio initialization ────────────────────────────────────────────────

void CC1101Driver::prepare_spi(InternalGPIOPin *clk, InternalGPIOPin *si, InternalGPIOPin *so) {
  this->so_ = so;
#ifdef USE_ESP32
  this->cold_start_ = esp_reset_reason() != ESP_RST_SW;
#endif
  // SWRS061I 19.1.2. Drive the power-up preamble before ESPHome assigns
  // the pins to the SPI peripheral. Keep CS high across bus initialization.
  this->cs_->digital_write(true);
  this->cs_->setup();
  this->cs_->digital_write(true);
  if (!this->cold_start_) return;
  si->setup();
  si->digital_write(false);
  clk->setup();
  clk->digital_write(true);
  esp_rom_delay_us(2);
  this->cs_->digital_write(false);
  esp_rom_delay_us(45);
  this->cs_->digital_write(true);
  esp_rom_delay_us(45);
  clk->digital_write(false);
}

bool CC1101Driver::wait_ready_() {
  // SO doubles as CHIP_RDYn while CSn is asserted. Do not clock any
  // command until the oscillator is ready. Bound failures on a broken bus.
  for (unsigned i = 0; i < 1000; ++i) {
    if (!this->so_->digital_read()) return true;
    esp_rom_delay_us(2);
  }
  if (++this->ready_timeouts_ == 1) ESP_LOGW(TAG, "SPI timeout waiting for SO low");
  return false;
}

bool CC1101Driver::init() {
  if (!this->so_) return false;
  this->spi_setup();
  // On a cold start SRES must be the first SPI command after the pulse.
  if (!this->cold_start_) {
    this->boot_marc_ = this->read_status_reliable_(CC1101_MARCSTATE);
    this->boot_rx_ = this->read_status_reliable_(CC1101_RXBYTES);
    this->boot_tx_ = this->read_status_reliable_(CC1101_TXBYTES);
    this->boot_pkt_ = this->read_status(CC1101_PKTSTATUS);
  }
  if (!this->reset()) return false;

  // Verify CC1101 is responding — known versions: 0x04, 0x14, 0x82 (per RadioLib)
  uint8_t partnum = this->read_status(CC1101_PARTNUM);
  uint8_t version = this->read_status(CC1101_VERSION);
  if (version == cc1101_status::VERSION_NOT_CONNECTED_LOW ||
      version == cc1101_status::VERSION_NOT_CONNECTED_HIGH) {
    // Run SPI diagnostics to help users identify wiring issues
    this->diagnose_spi_failure_(partnum, version);
    return false;
  }
  ESP_LOGI(TAG, "CC1101 detected: PARTNUM=0x%02x VERSION=0x%02x", partnum, version);

  // Verify SPI write path — catches MOSI wiring issues where reads work but writes don't
  if (!this->verify_spi_write_()) {
    ESP_LOGE(TAG, "SPI write verification failed — check MOSI wiring");
    return false;
  }

  return this->init_registers();
}

bool CC1101Driver::reset() {
  this->probing_ = false;
  {
    SpiTransaction txn(this);
    if (!txn) {
      ESP_LOGE(TAG, "SO not ready before SRES");
      return false;
    }
    const uint8_t status = this->transfer_byte(CC1101_SRES);
    esp_rom_delay_us(2);
    if ((status & 0x80) || !this->wait_ready_()) {
      ESP_LOGE(TAG, "SRES failed status=%02x", status);
      return false;
    }
  }
  delay_microseconds_safe(15);
  // A low SO alone could also be a disconnected or shorted pin.
  const auto marc = this->read_status_reliable_(CC1101_MARCSTATE);
  const auto iocfg0 = this->read_reg(CC1101_IOCFG0);
  if (marc != CC1101_MARCSTATE_IDLE || iocfg0 != 0x3f) {
    ESP_LOGE(TAG, "SRES verification failed MARCSTATE=%02x IOCFG0=%02x", marc, iocfg0);
    return false;
  }
  this->resets_ok_++;
  return true;
}

bool CC1101Driver::load_and_transmit(const uint8_t *pkt_buf, size_t len) {
  if (this->failed() || !this->tx_fsm_.is_idle()) {
    ESP_LOGW(TAG, "TX start rejected: radio unavailable or busy");
    return false;
  }

  if (pkt_buf == nullptr || len < 2 || len > CC1101_FIFO_LENGTH || pkt_buf[0] + 1U != len) {
    ESP_LOGW(TAG, "TX start rejected: invalid buffer ptr=%p len=%u", pkt_buf,
             static_cast<unsigned>(len));
    return false;
  }

  memcpy(this->tx_buf_, pkt_buf, len);
  this->tx_len_ = len;

  ESP_LOGVV(TAG, "load_and_transmit: %d data bytes", this->tx_buf_[0]);
  uint32_t now = millis();
  if (!this->tx_fsm_.Start(now)) {
    ESP_LOGW(TAG, "TX start rejected: FSM refused start");
    return false;
  }

  // Prepare synchronously so an immediate hardware failure reaches the caller.
  this->tx_fsm_.Poll(now);
  if (this->tx_fsm_.is_idle()) {
    return this->tx_terminal_result_ == Cc1101TxTerminalResult::Success;
  }

  return true;
}

TxPollResult CC1101Driver::poll_tx() {
  if (this->tx_fsm_.is_idle()) {
    return this->tx_terminal_result_ == Cc1101TxTerminalResult::Success
               ? TxPollResult::SUCCESS
               : TxPollResult::FAILED;
  }

  this->tx_fsm_.Poll(millis());
  if (!this->tx_fsm_.is_idle()) {
    return TxPollResult::PENDING;
  }
  return this->tx_terminal_result_ == Cc1101TxTerminalResult::Success
             ? TxPollResult::SUCCESS
             : TxPollResult::FAILED;
}

void CC1101Driver::abort_tx() {
  this->tx_fsm_.Abort(millis());
}

bool CC1101Driver::has_data() {
  if (this->mode() != RadioMode::RX) return false;
  return this->rx_ready_ != nullptr && this->rx_ready_->load(std::memory_order_acquire);
}

bool CC1101Driver::gdo_high_() const {
  return this->irq_pin_ && this->irq_pin_->digital_read();
}

bool CC1101Driver::defer_tx(uint32_t now) {
  if (!this->has_data() && !this->gdo_high_()) {
    this->waiting_for_rx_ = false;
    return false;
  }
  if (!this->waiting_for_rx_) {
    this->waiting_for_rx_ = true;
    this->rx_wait_start_ms_ = now;
  }
  if (now - this->rx_wait_start_ms_ < RX_WAIT_MS) return true;
  this->waiting_for_rx_ = false;
  return false;
}

size_t CC1101Driver::read_fifo(uint8_t *buf, size_t max_len) {
  // A new EOP after this point must remain pending, even if the task was
  // servicing an earlier frame. Never sample a partial count during sync.
  if (this->rx_ready_) this->rx_ready_->store(false, std::memory_order_release);
  this->probing_ = false;
  if (!this->gdo_high_()) {
    const uint8_t bytes = this->read_status_reliable_(CC1101_RXBYTES);
    if (bytes <= CC1101_FIFO_LENGTH + 1 && bytes <= max_len && !this->gdo_high_() && !this->has_data()) {
      if (!bytes || this->read_buf(CC1101_RXFIFO, buf, bytes)) return bytes;
    }
  }
  // An in-flight frame, overflow or failed SPI read needs a fresh snapshot.
  this->last_radio_check_ms_ = millis() - RADIO_WATCHDOG_INTERVAL;
  return 0;
}

void CC1101Driver::read_rx_offset(int32_t &hz) {
  // SWRS061I p.92 and SWRZ020E: signed FXTAL/2^14 steps. Discard
  // changing samples and any reading that overlapped the end of the frame.
  uint8_t a, b;
  if (this->has_data() || !this->gdo_high_() ||
      !this->read_buf(CC1101_FREQEST, &a, 1) || !this->read_buf(CC1101_FREQEST, &b, 1) ||
      a != b || this->has_data() || !this->gdo_high_()) return;
  hz = static_cast<int8_t>(a) * int64_t(XTAL_HZ) / 16384;
}

uint32_t CC1101Driver::next_health_ms(uint32_t now) const {
  const uint32_t interval = this->probing_ ? 50U : RADIO_WATCHDOG_INTERVAL;
  const uint32_t elapsed = now - (this->probing_ ? this->probe_ms_ : this->last_radio_check_ms_);
  return elapsed >= interval ? 0U : interval - elapsed;
}

RadioHealth CC1101Driver::check_health() {
  const uint32_t now = millis();
  if (this->mode() != RadioMode::RX || !this->tx_fsm_.is_idle()) return RadioHealth::OK;
  if (this->probing_ && (!this->gdo_high_() || this->has_data())) {
    this->probing_ = false;
    this->last_radio_check_ms_ = now - RADIO_WATCHDOG_INTERVAL;
  }
  if (this->next_health_ms(now) != 0) return RadioHealth::OK;
  this->last_radio_check_ms_ = now;
  const bool confirming = this->probing_;
  this->probing_ = false;

  const uint8_t marc = this->read_status_reliable_(CC1101_MARCSTATE);
  const uint8_t bytes = this->read_status_reliable_(CC1101_RXBYTES);
  const bool high = this->gdo_high_();
  // A falling edge can occur between the GPIO and SPI samples. Only a
  // persistent disagreement without a completed frame requires recovery.
  const bool check_sync = marc == CC1101_MARCSTATE_RX && high && !(bytes & 0x80);
  const uint8_t pkt = check_sync ? this->read_status_reliable_(CC1101_PKTSTATUS) : 0;
  const bool mismatch = check_sync && (pkt == 0xff || !(pkt & 1)) && this->gdo_high_() && !this->has_data();
  // Ignore a single transition or incoherent SPI sample, never an indefinite stall.
  const bool invalid = marc == 0 || marc > CC1101_MARCSTATE_TXFIFO_UFLOW ||
                       (bytes & 0x7f) > CC1101_FIFO_LENGTH + 1;
  if (invalid || mismatch || (marcstate_is_transient(marc) && !(bytes & 0x80))) {
    if (!this->suspect_) {
      this->suspect_ = true;
      return RadioHealth::OK;
    }
    ESP_LOGW(TAG, "Unstable radio marc=%02x bytes=%02x GDO0=%d pkt=%02x", marc, bytes, high, pkt);
    this->suspect_ = false;
    return RadioHealth::STUCK;
  }
  this->suspect_ = false;
  if (marc == CC1101_MARCSTATE_RXFIFO_OFLOW || (bytes & cc1101_status::RXBYTES_OVERFLOW_BIT)) {
    ESP_LOGW(TAG, "RX overflow marc=%02x bytes=%02x GDO0=%d", marc, bytes, high);
    this->stat_fifo_overflows_++;
    this->rx_recovery_pending_ = true;
    return RadioHealth::FIFO_OVERFLOW;
  }
  if (marc == CC1101_MARCSTATE_RX) {
    if (high) {
      // TI SWRZ020E p.8: RX can wedge with 65 bytes, no overflow flag and
      // no falling edge. Recheck after more than a full packet airtime.
      if (!this->gdo_high_() || this->has_data()) return RadioHealth::OK;
      if (confirming && bytes == this->probe_bytes_) {
        const bool full = bytes == CC1101_FIFO_LENGTH + 1;
        if (full) {
          this->hidden_overflows_++;
          this->stat_fifo_overflows_++;
        }
        ESP_LOGW(TAG, "RX stalled bytes=%u GDO0=1 pkt=%02x hidden_overflow=%d", bytes, pkt, full);
        this->rx_recovery_pending_ = true;
        return full ? RadioHealth::FIFO_OVERFLOW : RadioHealth::STUCK;
      }
      this->probing_ = true;
      this->probe_ms_ = now;
      this->probe_bytes_ = bytes;
    } else if (bytes && this->rx_ready_ && !this->rx_ready_->exchange(true)) {
      this->orphan_drains_++;
      ESP_LOGD(TAG, "RX rescheduled without pending IRQ bytes=%u", bytes);
    } else if (!bytes && !this->pll_locked_()) {
      this->watchdog_pending_ = true;
      return RadioHealth::STUCK;
    }
    return RadioHealth::OK;
  }
  this->watchdog_pending_ = true;
  ESP_LOGW(TAG, "Unexpected MARCSTATE=%02x", marc);
  return marc == CC1101_MARCSTATE_IDLE ? RadioHealth::STUCK : RadioHealth::UNRECOVERABLE;
}

void CC1101Driver::recover() {
  if (this->failed()) {
    this->reinitialize_();
    return;
  }
  const bool rx_only = this->rx_recovery_pending_;
  this->rx_recovery_pending_ = false;
  const uint8_t marc = this->read_status_reliable_(CC1101_MARCSTATE);
  bool ok;
  if (!rx_only && marc == CC1101_MARCSTATE_RX && this->watchdog_pending_) {
    // MCSM0.FS_AUTOCAL=1 recalibrates on IDLE -> RX. Preserve both FIFOs.
    if (this->has_data() || this->gdo_high_()) {
      this->watchdog_pending_ = false;
      return;
    }
    ok = this->enter_idle_() && this->write_cmd(CC1101_SRX) && this->wait_rx();
  } else if (!rx_only && marc == CC1101_MARCSTATE_IDLE) {
    // A standalone CC1101 reset also leaves IDLE, with GDO0 outputting a clock.
    // Entering RX with the power-on register image would silently lose Elero.
    ok = this->inspect_config_() && this->write_cmd(CC1101_SRX) && this->wait_rx();
  } else {
    ok = this->flush_and_rx(!rx_only);
  }
  if (!ok) {
    this->rx_failures_++;
    ESP_LOGE(TAG, "RX recovery failed, previous MARCSTATE=%02x", marc);
    this->reinitialize_();
  } else if (rx_only || this->watchdog_pending_) {
    this->stat_watchdog_recoveries_++;
    ESP_LOGI(TAG, "Watchdog recovery RX confirmed rx_only=%d", rx_only);
  }
  this->watchdog_pending_ = false;
}

bool CC1101Driver::inspect_config_() {
  bool valid = true;
  const uint8_t expected[][2] = {
      {CC1101_IOCFG0, GDO_PACKET}, {CC1101_PKTCTRL1, PKTCTRL1}, {CC1101_PKTCTRL0, 0x45},
      {CC1101_MDMCFG4, MDMCFG4}, {CC1101_MDMCFG3, MDMCFG3}, {CC1101_PKTLEN, CC1101_MAX_BODY},
      {CC1101_SYNC1, SYNC1}, {CC1101_SYNC0, SYNC0}, {CC1101_MDMCFG2, MDMCFG2}, {CC1101_FOCCFG, FOCCFG},
      {CC1101_BSCFG, BSCFG},
      {CC1101_MDMCFG1, MDMCFG1}, {CC1101_MCSM0, 0x18}, {CC1101_MCSM1, 0x3f},
      {CC1101_FREQ2, this->freq2_}, {CC1101_FREQ1, this->freq1_}, {CC1101_FREQ0, this->freq0_}};
  for (const auto &reg : expected) {
    const auto value = this->read_reg(reg[0]);
    if (value != reg[1] && this->read_reg(reg[0]) != reg[1]) {
      valid = false;
      this->config_errors_++;
      ESP_LOGW(TAG, "Register %02x expected=%02x actual=%02x", reg[0], reg[1], value);
    }
  }
  return valid;
}

bool CC1101Driver::pll_locked_() {
  // TI SWRZ020E p.3: check after calibration, never against the startup value.
  // FSCAL1 is six bits. A bus failure (0xff) cannot prove lock either.
  for (int i = 0; i < 2; ++i) {
    if (this->read_reg(CC1101_FSCAL1) < 0x3f) return true;
  }
  ESP_LOGW(TAG, "PLL lock could not be verified");
  return false;
}

void CC1101Driver::log_diagnostics() const {
  ESP_LOGI(TAG, "DIAG_SPI cold=%d reset_ok=%u ready_timeouts=%u", this->cold_start_,
           unsigned(this->resets_ok_.load()), unsigned(this->ready_timeouts_.load()));
  if (!this->cold_start_) {
    ESP_LOGI(TAG, "DIAG_PRE_RESET MARCSTATE=%02x RXBYTES=%02x TXBYTES=%02x PKTSTATUS=%02x",
             this->boot_marc_, this->boot_rx_, this->boot_tx_, this->boot_pkt_);
  }
  ESP_LOGI(TAG, "DIAG_CC1101 overflow=%u hidden=%u rescheduled=%u recovered=%u failed=%u reg_errors=%u tx_irq=%u tx_fallback=%u",
           unsigned(this->overflow_count()), unsigned(this->hidden_overflows_.load()), unsigned(this->orphan_drains_.load()),
           unsigned(this->watchdog_count()), unsigned(this->rx_failures_.load()), unsigned(this->config_errors_.load()),
           unsigned(this->tx_irq_.load()), unsigned(this->tx_fallback_.load()));
}

void CC1101Driver::set_frequency_regs(uint8_t f2, uint8_t f1, uint8_t f0) {
  this->freq2_ = f2;
  this->freq1_ = f1;
  this->freq0_ = f0;
  if (!this->reinitialize_()) return;
  ESP_LOGI(TAG, "CC1101 re-initialised: freq2=0x%02x freq1=0x%02x freq0=0x%02x", f2, f1, f0);
}

void CC1101Driver::dump_config() {
  ESP_LOGCONFIG(TAG, "  Radio: CC1101");
  ESP_LOGCONFIG(TAG, "  freq2: 0x%02x, freq1: 0x%02x, freq0: 0x%02x",
                this->freq2_, this->freq1_, this->freq0_);
}

// ─── Boot Diagnostics ────────────────────────────────────────────────────

void CC1101Driver::diagnose_spi_failure_(uint8_t partnum, uint8_t version) {
  if (partnum == 0x00 && version == 0x00) {
    ESP_LOGE(TAG, "SPI reads all zeros — MISO stuck low or chip not powered");
    ESP_LOGE(TAG, "  Check: VCC connected? MISO wired correctly? CS reaching chip?");
  } else if (partnum == 0xFF && version == 0xFF) {
    ESP_LOGE(TAG, "SPI reads all ones — MISO stuck high or chip not connected");
    ESP_LOGE(TAG, "  Check: CC1101 module powered? SPI wiring intact?");
  } else {
    ESP_LOGE(TAG, "CC1101 not responding (PARTNUM=0x%02x VERSION=0x%02x)", partnum, version);
    ESP_LOGE(TAG, "  Expected PARTNUM=0x00, VERSION=0x04 or 0x14");
  }
}

bool CC1101Driver::verify_spi_write_() {
  // Write the operational value to FSCTRL1 and read it back.
  // 0x08 uses only bits [4:0] — the writable portion of FSCTRL1.
  // This doubles as early initialization — init_registers() writes the same value.
  static constexpr uint8_t FSCTRL1_VALUE = 0x08;
  if (!this->write_reg(CC1101_FSCTRL1, FSCTRL1_VALUE)) return false;
  bool ok = false;
  uint8_t readback = this->read_reg(CC1101_FSCTRL1, &ok);
  if (!ok || readback != FSCTRL1_VALUE) {
    ESP_LOGE(TAG, "SPI write check failed: wrote 0x%02x to FSCTRL1, read back 0x%02x",
             FSCTRL1_VALUE, readback);
    return false;
  }
  return true;
}

// ─── Register Initialization ──────────────────────────────────────────────

bool CC1101Driver::reinitialize_() {
  // The GDO0 reset default is a clock output. Mask it until packet mode
  // has been restored. Initial boot attaches the ISR only after init().
#ifdef USE_ESP32
  const auto pin = static_cast<gpio_num_t>(this->irq_pin_->get_pin());
  gpio_intr_disable(pin);
#endif
  this->waiting_for_rx_ = this->suspect_ = this->probing_ = false;
  this->last_radio_check_ms_ = millis();
  const bool ok = this->reset() && this->init_registers();
  if (!ok) {
    ESP_LOGE(TAG, "Radio reinitialization failed");
    this->failed_ = true;
    return false;
  }
  if (this->rx_ready_) this->rx_ready_->store(false);
  if (this->tx_done_) this->tx_done_->store(false);
  this->mode_.store(RadioMode::RX);
#ifdef USE_ESP32
  gpio_intr_enable(pin);
#endif
  this->failed_.store(false);
  return true;
}

bool CC1101Driver::init_registers() {
  // Retain the existing PA setting for all eight entries.
  uint8_t patable_data[] = {0xc0, 0xc0, 0xc0, 0xc0, 0xc0, 0xc0, 0xc0, 0xc0};

  // Elero profile (GFSK, 76.77 kBaud with a 26 MHz crystal).
  // Values derived from TI SmartRF Studio and Elero protocol reverse-engineering.
  // Reference: https://github.com/QuadCorei8085/elero_protocol
  const uint8_t config[][2] = {
      {CC1101_FSCTRL1, 0x08}, {CC1101_FSCTRL0, 0x00}, {CC1101_FREQ2, this->freq2_},
      {CC1101_FREQ1, this->freq1_}, {CC1101_FREQ0, this->freq0_}, {CC1101_MDMCFG4, MDMCFG4},
      {CC1101_MDMCFG3, MDMCFG3}, {CC1101_MDMCFG2, MDMCFG2}, {CC1101_MDMCFG1, MDMCFG1},
      {CC1101_MDMCFG0, 0xF8}, {CC1101_CHANNR, 0x00}, {CC1101_DEVIATN, 0x43},
      {CC1101_FREND1, 0xB6}, {CC1101_FREND0, 0x10}, {CC1101_MCSM0, 0x18},
      {CC1101_MCSM1, 0x3F}, {CC1101_FOCCFG, FOCCFG}, {CC1101_BSCFG, BSCFG},
      {CC1101_AGCCTRL2, 0xC7}, {CC1101_AGCCTRL1, 0x00}, {CC1101_AGCCTRL0, 0xB2},
      {CC1101_FSCAL3, 0xEA}, {CC1101_FSCAL2, 0x2A}, {CC1101_FSCAL1, 0x00},
      {CC1101_FSCAL0, 0x1F}, {CC1101_TEST2, 0x81},
      {CC1101_TEST1, 0x35}, {CC1101_TEST0, 0x09}, {CC1101_IOCFG0, GDO_PACKET},
      {CC1101_PKTCTRL1, PKTCTRL1}, {CC1101_PKTCTRL0, 0x45}, {CC1101_ADDR, 0x00},
      {CC1101_PKTLEN, CC1101_MAX_BODY}, {CC1101_SYNC1, SYNC1}, {CC1101_SYNC0, SYNC0},
  };
  for (const auto &reg : config) {
    if (!this->write_reg(reg[0], reg[1])) return false;
  }
  if (!this->write_burst(CC1101_PATABLE, patable_data, 8)) return false;
  uint8_t pa[8];
  if (!this->read_buf(CC1101_PATABLE, pa, sizeof(pa)) || memcmp(pa, patable_data, sizeof(pa)) != 0) {
    ESP_LOGE(TAG, "PATABLE readback failed");
    return false;
  }
  if (!this->inspect_config_()) return false;
  return this->write_cmd(CC1101_SRX) && this->wait_rx();
}

// ─── TX State Machine ─────────────────────────────────────────────────────

bool CC1101Driver::enter_idle_() {
  this->probing_ = false;
  (void) this->write_cmd(CC1101_SIDLE);

  uint8_t marcstate = 0;
  for (uint8_t i = 0; i < TX_START_PROOF_POLLS; ++i) {
    esp_rom_delay_us(50);
    marcstate = this->read_status_reliable_(CC1101_MARCSTATE);
    if (marcstate == CC1101_MARCSTATE_IDLE) return true;
  }
  ESP_LOGW(TAG, "SIDLE failed, MARCSTATE=0x%02x", marcstate);
  return false;
}

bool CC1101Driver::tx_prepare_for_fsm() {
  // defer_tx() yields to RX for one maximum frame. If sync is still
  // asserted, SIDLE can leave partial data ahead of the next response.
  const bool interrupted_rx = this->gdo_high_();
  if (!this->enter_idle_()) return false;
  // A radio-only reset can happen before the next health deadline.
  // Never send using the power-on register image.
  if (this->read_reg(CC1101_IOCFG0) != GDO_PACKET) return false;
  if (interrupted_rx && !this->flush_rx_idle_()) return false;
  if (!this->write_cmd(CC1101_SFTX)) return false;
  esp_rom_delay_us(100);

  if (!this->write_burst(CC1101_TXFIFO, this->tx_buf_, static_cast<uint8_t>(this->tx_len_)) ||
      this->read_status_reliable_(CC1101_TXBYTES) != this->tx_len_) {
    ESP_LOGW(TAG, "Prepare: FIFO write verification failed");
    return false;
  }

  if (this->tx_done_ != nullptr) {
    this->tx_done_->store(false, std::memory_order_release);
  }

  return this->write_cmd(CC1101_STX);
}

Cc1101TxPhaseResult CC1101Driver::tx_wait_started_for_fsm() {
  for (uint8_t i = 0; i < TX_START_PROOF_POLLS; ++i) {
    esp_rom_delay_us(50);
    uint8_t marcstate = this->read_status_reliable_(CC1101_MARCSTATE);
    if (marcstate == CC1101_MARCSTATE_TX) {
      return Cc1101TxPhaseResult::Succeeded;
    }
  }

  uint8_t marcstate = this->read_status_reliable_(CC1101_MARCSTATE);
  ESP_LOGW(TAG, "WaitTxStarted: STX failed, MARCSTATE=0x%02x", marcstate);
  return Cc1101TxPhaseResult::Failed;
}

Cc1101TxPhaseResult CC1101Driver::tx_wait_done_for_fsm() {
  switch (this->tx_check_done_result_()) {
    case TxDoneCheckResult::Pending:
      return Cc1101TxPhaseResult::Pending;
    case TxDoneCheckResult::Succeeded:
      return Cc1101TxPhaseResult::Succeeded;
    case TxDoneCheckResult::FailedTxBytesNotEmpty:
    case TxDoneCheckResult::FailedTimeout:
      return Cc1101TxPhaseResult::Failed;
  }
  return Cc1101TxPhaseResult::Failed;
}

CC1101Driver::TxDoneCheckResult CC1101Driver::tx_check_done_result_() {
  const bool irq = this->tx_done_ && this->tx_done_->load(std::memory_order_acquire);
  if (irq) esp_rom_delay_us(50);
  // A late RX edge can race with the switch to TX. Even an empty FIFO
  // cannot prove that the final bits have left the modulator (SWRZ020E p.10).
  const uint8_t marc = this->read_status_reliable_(CC1101_MARCSTATE);
  if (marc == CC1101_MARCSTATE_TXFIFO_UFLOW) return TxDoneCheckResult::FailedTxBytesNotEmpty;
  const bool ended = marc == CC1101_MARCSTATE_IDLE || marc == CC1101_MARCSTATE_RX;
  const bool switching = marc == CC1101_MARCSTATE_TX_END || marc == CC1101_MARCSTATE_TXRX_SWITCH;
  if (ended || (irq && switching)) {
    uint8_t bytes = this->read_status_reliable_(CC1101_TXBYTES);
    if (bytes != 0) {
      esp_rom_delay_us(100);
      bytes = this->read_status_reliable_(CC1101_TXBYTES);
      if (bytes != 0) {
        ESP_LOGE(TAG, "TX verification failed, TXBYTES=0x%02x", bytes);
        return TxDoneCheckResult::FailedTxBytesNotEmpty;
      }
    }
    if (irq) this->tx_irq_++;
    else this->tx_fallback_++;
    return TxDoneCheckResult::Succeeded;
  }

  uint32_t elapsed = millis() - this->tx_state_enter_time_;
  if (elapsed > TX_DONE_TIMEOUT_MS) {
    ESP_LOGE(TAG, "TX timeout in WaitTxDone after %ums", static_cast<unsigned>(elapsed));
    return TxDoneCheckResult::FailedTimeout;
  }
  return TxDoneCheckResult::Pending;
}

Cc1101TxPhaseResult CC1101Driver::tx_return_to_rx_for_fsm() {
  uint32_t elapsed = millis() - this->tx_state_enter_time_;
  uint8_t marcstate = this->read_status_reliable_(CC1101_MARCSTATE);
  if (marcstate == CC1101_MARCSTATE_IDLE) {
    (void) this->write_cmd(CC1101_SRX);
    esp_rom_delay_us(100);
    marcstate = this->read_status_reliable_(CC1101_MARCSTATE);
  }

  if (marcstate != CC1101_MARCSTATE_RX) {
    if (marcstate_is_transient(marcstate) && elapsed <= RX_READY_TIMEOUT_MS) {
      ESP_LOGD(TAG, "ReturnToRx: waiting for RX MARCSTATE=0x%02x after %ums", marcstate,
               static_cast<unsigned>(elapsed));
      return Cc1101TxPhaseResult::Pending;
    }
    ESP_LOGW(TAG, "ReturnToRx: radio not RX-ready, MARCSTATE=0x%02x after %ums", marcstate,
             static_cast<unsigned>(elapsed));
    return Cc1101TxPhaseResult::Failed;
  }

  // TXBYTES=0 alone cannot prove synthesizer lock. Check the TX calibration
  // after EOP, never abort an on-air packet just to sample FSCAL1.
  if (!this->pll_locked_()) return Cc1101TxPhaseResult::Failed;
  uint8_t rxbytes = this->read_status_reliable_(CC1101_RXBYTES);
  // One RX path for completed frames, in-flight packets and overflows.
  if (rxbytes) {
    if (this->rx_ready_ != nullptr) {
      this->rx_ready_->store(true, std::memory_order_release);
    }
  }

  this->mode_.store(RadioMode::RX, std::memory_order_release);
  return Cc1101TxPhaseResult::Succeeded;
}

void CC1101Driver::tx_on_state_enter_for_fsm(Cc1101TxState, uint32_t now) {
  this->tx_state_enter_time_ = now;
}

void CC1101Driver::tx_set_terminal_result_for_fsm(Cc1101TxTerminalResult result) {
  this->tx_terminal_result_ = result;
}

void CC1101Driver::tx_set_mode_for_fsm(RadioMode mode) {
  this->mode_.store(mode, std::memory_order_release);
}

void CC1101Driver::tx_recover_for_fsm() {
  this->stat_tx_recover_.fetch_add(1, std::memory_order_relaxed);

  // A failed SIDLE leaves software in TX with no further TX polls. Escalate
  // immediately instead of waiting for another command to restore RX.
  if (!this->flush_and_rx()) this->reinitialize_();
}

// ─── Radio Control ────────────────────────────────────────────────────────

bool CC1101Driver::flush_rx_idle_() {
  if (this->rx_ready_) this->rx_ready_->store(false, std::memory_order_release);
  return this->write_cmd(CC1101_SFRX) && this->read_status_reliable_(CC1101_RXBYTES) == 0;
}

bool CC1101Driver::flush_and_rx(bool flush_tx) {
  if (!this->enter_idle_() || this->read_reg(CC1101_IOCFG0) != GDO_PACKET) return false;
  if (this->tx_done_) this->tx_done_->store(false, std::memory_order_release);
  if (!this->flush_rx_idle_()) return false;
  if (flush_tx && !this->write_cmd(CC1101_SFTX)) return false;

  // Route the first post-recovery packet to RX before issuing SRX.
  this->mode_.store(RadioMode::RX, std::memory_order_release);
  return this->write_cmd(CC1101_SRX) && this->wait_rx();
}

// ─── SPI Communication ───────────────────────────────────────────────────

bool CC1101Driver::write_reg(uint8_t addr, uint8_t data) {
  uint8_t status;
  {
    SpiTransaction txn(this);
    if (!txn) return false;
    status = this->transfer_byte(addr);
    this->write_byte(data);
  }  // CS released here
  delay_microseconds_safe(15);

  if ((status & cc1101_status::SPI_STATE_MASK) == cc1101_status::SPI_STATE_RXFIFO_OVERFLOW) {
    ESP_LOGW(TAG, "SPI write_reg 0x%02x: RXFIFO overflow (status=0x%02x)", addr, status);
    return false;
  }
  return true;
}

bool CC1101Driver::write_burst(uint8_t addr, uint8_t *data, uint8_t len) {
  uint8_t status;
  {
    SpiTransaction txn(this);
    if (!txn) return false;
    status = this->transfer_byte(addr | CC1101_WRITE_BURST);
    this->write_array(data, len);
  }  // CS released here
  delay_microseconds_safe(15);

  if ((status & cc1101_status::SPI_STATE_MASK) == cc1101_status::SPI_STATE_RXFIFO_OVERFLOW) {
    ESP_LOGW(TAG, "SPI write_burst 0x%02x (%d bytes): RXFIFO overflow (status=0x%02x)", addr, len, status);
    return false;
  }
  return true;
}

bool CC1101Driver::write_cmd(uint8_t cmd) {
  uint8_t status;
  {
    SpiTransaction txn(this);
    if (!txn) return false;
    status = this->transfer_byte(cmd);
  }  // CS released here
  delay_microseconds_safe(15);

  if ((status & cc1101_status::SPI_STATE_MASK) == cc1101_status::SPI_STATE_RXFIFO_OVERFLOW) {
    ESP_LOGW(TAG, "SPI write_cmd 0x%02x: RXFIFO overflow (status=0x%02x)", cmd, status);
    return false;
  }
  return true;
}

bool CC1101Driver::wait_rx() {
  ESP_LOGVV(TAG, "wait_rx");
  uint8_t marc = 0;
  unsigned retries = 0;
  for (unsigned attempt = 0; attempt < 200; ++attempt) {
    marc = this->read_status_reliable_(CC1101_MARCSTATE);
    if (marc == CC1101_MARCSTATE_RX) {
      if (this->pll_locked_()) return true;
      // SWRS061I 22.1: recalibrate via IDLE -> RX. Bound retries on a faulty module.
      if (++retries > 2 || !this->enter_idle_() || !this->write_cmd(CC1101_SRX)) break;
    }
    if (marc == 0xff) break;
    delay_microseconds_safe(200);
  }
  ESP_LOGE(TAG, "Failed waiting for RX: MARCSTATE=0x%02x", marc);
  return false;
}

uint8_t CC1101Driver::read_reg(uint8_t addr, bool *ok) {
  if (addr > CC1101_TEST0) {
    ESP_LOGW(TAG, "read_reg(0x%02x): addr > 0x2E is a status register, use read_status() instead", addr);
  }

  uint8_t status;
  uint8_t data;
  {
    SpiTransaction txn(this);
    if (!txn) {
      if (ok) *ok = false;
      return 0xff;
    }
    status = this->transfer_byte(addr | CC1101_READ_SINGLE);
    data = this->read_byte();
  }  // CS released here
  delay_microseconds_safe(15);

  if ((status & cc1101_status::SPI_STATE_MASK) == cc1101_status::SPI_STATE_RXFIFO_OVERFLOW) {
    ESP_LOGW(TAG, "SPI read_reg 0x%02x: RXFIFO overflow (status=0x%02x)", addr, status);
    if (ok != nullptr) {
      *ok = false;
    }
  } else if (ok != nullptr) {
    *ok = true;
  }
  return data;
}

uint8_t CC1101Driver::read_status(uint8_t addr) {
  uint8_t data;
  {
    SpiTransaction txn(this);
    if (!txn) return 0xff;
    this->write_byte(addr | CC1101_READ_BURST);
    data = this->read_byte();
  }  // CS released here
  delay_microseconds_safe(15);
  return data;
}

uint8_t CC1101Driver::read_status_reliable_(uint8_t addr) {
  // SWRZ020E pp.4-6: MARCSTATE and FIFO counts cross clock domains.
  uint8_t previous = this->read_status(addr);
  for (unsigned i = 0; i < 10; ++i) {
    const uint8_t current = this->read_status(addr);
    if (previous == current) return current;
    previous = current;
  }
  return 0xff;
}

bool CC1101Driver::read_buf(uint8_t addr, uint8_t *buf, uint8_t len) {
  {
    SpiTransaction txn(this);
    if (!txn) return false;
    this->write_byte(addr | CC1101_READ_BURST);
    this->read_array(buf, len);
  }  // CS released here
  delay_microseconds_safe(15);
  return true;
}

}  // namespace elero
}  // namespace esphome
