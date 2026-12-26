#pragma once

#include "esphome/core/component.h"
#include "esphome/core/hal.h"
#include "../driver/cc1101_driver.h"
#include "command_sender.h"
#include "../protocol/profile.h"
#include "esphome/core/optional.h"
#include <vector>
#include <atomic>

#ifdef USE_ESP32
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>
#endif

// Elero RF protocol implementation based on reverse-engineered specifications.
// Protocol documentation: https://github.com/QuadCorei8085/elero_protocol
// Additional protocol research: https://github.com/stanleypa/eleropy

namespace esphome {

#ifdef USE_SENSOR
namespace sensor {
class Sensor;
}
#endif

namespace elero {

class YamlCover;

// ─── RF Task IPC Structs ─────────────────────────────────────────────────────

/// Request from main loop -> RF task (via tx_queue).
/// TX and frequency updates use the same radio task.
struct RfTaskRequest {
  enum class Type : uint8_t { TX, REINIT_FREQ } type;
  uint32_t diagnostic_epoch{0};
  uint32_t queued_us{0};
  uint32_t generation{0};
  uint8_t packets{1};
  CommandSender *client{nullptr};  ///< TX: completion callback target (owned by the YAML cover)
  union {
    packet::TxParams cmd;                            ///< TX: command to transmit
    struct { uint8_t f2, f1, f0; } freq;         ///< REINIT_FREQ: new frequency registers
  };

  RfTaskRequest() : type(Type::TX), client(nullptr), cmd{} {}
};

/// Result from RF task -> main loop (via tx_done_queue).
struct TxResult {
  CommandSender *client{nullptr};
  bool success{false};
  uint32_t timestamp_ms{0};
  uint8_t raw_len{0};
  uint8_t raw[CC1101_FIFO_LENGTH]{};
  uint32_t generation{0};
};

class Elero : public Component {
 public:
  void setup() override;
  void loop() override;

  static void IRAM_ATTR interrupt(Elero *arg);
  void dump_config() override;
  float get_setup_priority() const override { return setup_priority::DATA; }

  /// Dispatch a decoded packet (slow path — logging and cover updates).
  /// Called from main loop only (Core 1).
  void dispatch_packet(const RfPacketInfo &pkt);

  // Non-blocking TX API for CommandSender.
  // Posts command to RF task queue. Returns true if queued, false if queue full.
  // Completion is notified asynchronously via CommandSender::on_tx_complete() on Core 1.
  [[nodiscard]] bool request_tx(CommandSender *client, const packet::TxParams &cmd, uint8_t packets = 1);

#ifdef USE_SENSOR
  void set_stats_tx_success_sensor(sensor::Sensor *s) { stats_tx_success_ = s; }
  void set_stats_tx_fail_sensor(sensor::Sensor *s) { stats_tx_fail_ = s; }
  void set_stats_rx_packets_sensor(sensor::Sensor *s) { stats_rx_packets_ = s; }
  void set_stats_rx_drops_sensor(sensor::Sensor *s) { stats_rx_drops_ = s; }
  void set_stats_last_rx_age_sensor(sensor::Sensor *s) { stats_last_rx_age_ = s; }
#endif

  // ── Radio driver ──────────────────────────────────────────────────────────
  void set_driver(CC1101Driver *d) { driver_ = d; }
  CC1101Driver *get_driver() const { return driver_; }

  // ── IRQ pin (GDO0) ────────
  void set_irq_pin(InternalGPIOPin *pin) { irq_pin_ = pin; }
  void set_freq0(uint8_t freq) { freq0_.store(freq); }
  void set_freq1(uint8_t freq) { freq1_.store(freq); }
  void set_freq2(uint8_t freq) { freq2_.store(freq); }

  void set_version(const char *version) { version_ = version; }
  const char *get_version() const { return version_; }
  uint32_t diagnostic_tx_success() const { return stat_tx_success_; }
  uint32_t diagnostic_tx_fail() const { return stat_tx_fail_; }
  uint32_t diagnostic_rx_packets() const { return stat_rx_packets_; }
  uint32_t diagnostic_rx_drops() const { return stat_rx_drops_.load(); }
  uint32_t diagnostic_fifo_overflows() const { return driver_ ? driver_->overflow_count() : 0; }
  uint32_t diagnostic_watchdog_recoveries() const { return driver_ ? driver_->watchdog_count() : 0; }

  // Runtime only: 0 normal, 1 listen-only, 2 explicit probes without polling.
  // Wait for diagnostic_ready() before starting a measurement window.
  bool set_diagnostic_mode(int mode);
  int diagnostic_mode() const { return diagnostic_epoch_.load() & 3U; }
  bool normal_control_enabled() const {
    const auto epoch = diagnostic_epoch_.load();
    return !(epoch & 3U) && diagnostic_applied_epoch_.load() == epoch && !is_failed() && driver_ && !driver_->failed();
  }
  bool diagnostic_ready() const;
  bool diagnostic_tx_allowed(bool explicit_probe) const;
  void log_diagnostics() const;


  void add_cover(YamlCover *cover) { covers_.push_back(cover); }

  void reinit_frequency(uint8_t freq2, uint8_t freq1, uint8_t freq0);
  uint8_t get_freq0() const { return freq0_.load(); }
  uint8_t get_freq1() const { return freq1_.load(); }
  uint8_t get_freq2() const { return freq2_.load(); }

 private:
  // ─── Protocol-level methods (stay on Elero — not hardware) ─────────────────
  [[nodiscard]] optional<RfPacketInfo> decode_packet(const uint8_t *buf, size_t buf_len);
  void decode_fifo_packets_(size_t fifo_count, int32_t offset_hz);  // Parse multiple packets from FIFO buffer

  // ─── RF task entry point ───────────────────────────────────────────────────
#ifdef USE_ESP32
  static void rf_task_func_(void *arg);
#endif

  // ─── ISR-shared state ──────────────────────────────────────────────────────
  ISRInternalGPIOPin irq_isr_pin_;
  std::atomic<bool> capture_sync_{false}, rx_sync_{false};
  std::atomic<bool> rx_ready_{false};   ///< ISR→RF task: RX packet available
  std::atomic<bool> tx_done_{false};    ///< ISR→RF task: TX transmission complete

  // ─── RF task-exclusive state (never accessed from main loop after setup) ───
  uint8_t msg_rx_[CC1101_FIFO_LENGTH + 1]; ///< RX FIFO buffer (RF task only)
  uint8_t msg_tx_[CC1101_FIFO_LENGTH]; ///< TX packet buffer (RF task only)

  // ─── Atomic state (written by RF task, read by main loop) ──────────────────
  std::atomic<uint8_t> freq0_{defaults::FREQ0};
  std::atomic<uint8_t> freq1_{defaults::FREQ1};
  std::atomic<uint8_t> freq2_{defaults::FREQ2};
  // Low two bits hold mode; upper bits invalidate work from earlier windows.
  std::atomic<uint32_t> diagnostic_epoch_{0};
  std::atomic<uint32_t> diagnostic_applied_epoch_{0};
  uint32_t diagnostic_reported_epoch_{0};  ///< Main loop only.

  // ─── Main loop-exclusive state ─────────────────────────────────────────────
  CC1101Driver *driver_{nullptr};
  InternalGPIOPin *irq_pin_{nullptr};
  std::vector<YamlCover *> covers_;
  void cancel_pending_();

  const char *version_{"unknown"};

  // ─── RF Stats (mixed core access) ──────────────────────────────────────────
  // Core 0 atomics (incremented on RF task, read on Core 1)
  std::atomic<uint32_t> stat_rx_drops_{0};
  std::atomic<uint32_t> max_rf_gap_ms_{0};
  std::atomic<uint32_t> max_queue_us_{0}, idle_timeouts_{0}, idle_notifies_{0};
  std::atomic<uint32_t> stat_tx_attempts_{0};
  std::atomic<uint32_t> stat_tx_completed_{0};
  std::atomic<uint32_t> stat_tx_cancelled_{0};
  std::atomic<uint32_t> stat_rx_irqs_{0};
  std::atomic<uint32_t> stat_fifo_reads_{0};
  std::atomic<uint32_t> stat_fifo_bytes_{0};
  std::atomic<uint32_t> stat_rx_frames_{0};
  std::atomic<uint32_t> stat_rx_incomplete_{0};
  std::atomic<uint32_t> stat_rx_tail_bytes_{0};
  std::atomic<uint32_t> stat_rx_rejected_{0};
  std::atomic<uint32_t> stat_rx_bad_crc_{0};

  // Core 1 only (incremented and read on main loop)
  uint32_t stat_tx_success_{0};
  uint32_t stat_tx_fail_{0};
  uint32_t stat_rx_packets_{0};
  uint32_t stat_last_rx_ms_{0};
  uint32_t last_stats_publish_ms_{0};

  void publish_stats_();

#ifdef USE_SENSOR
  // Optional RF sensors
  sensor::Sensor *stats_tx_success_{nullptr};
  sensor::Sensor *stats_tx_fail_{nullptr};
  sensor::Sensor *stats_rx_packets_{nullptr};
  sensor::Sensor *stats_rx_drops_{nullptr};
  sensor::Sensor *stats_last_rx_age_{nullptr};
#endif

  // ─── FreeRTOS IPC (cross-core communication) ──────────────────────────────
#ifdef USE_ESP32
  bool enqueue_rf_(RfTaskRequest &req);
  TaskHandle_t rf_task_handle_{nullptr};
  QueueHandle_t rx_queue_handle_{nullptr};       ///< RF task -> main loop: RfPacketInfo
  QueueHandle_t tx_queue_handle_{nullptr};       ///< Main loop -> RF task: RfTaskRequest
  QueueHandle_t tx_done_queue_handle_{nullptr};  ///< RF task -> main loop: TxResult
#endif
};

}  // namespace elero
}  // namespace esphome
