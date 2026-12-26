#include "elero.h"
#include "protocol/elero_packet.h"
#ifdef USE_ELERO_COVER
#include "cover/yaml_cover.h"
#endif
#include "esphome/core/log.h"
#include "esphome/core/hal.h"
#include "esphome/core/alloc_helpers.h"  // format_hex_pretty
#include "esphome/core/helpers.h"
#include <cstring>
#include <algorithm>

#ifdef USE_ESP32
#include <esp_timer.h>
#include <esp_task_wdt.h>
#include <driver/gpio.h>
#endif

#ifdef USE_SENSOR
#include "esphome/components/sensor/sensor.h"
#endif

namespace esphome {
namespace elero {

static const char *const TAG = "elero";
static const char *const TAG_RF = "elero.rf";

void Elero::cancel_pending_() {
#ifdef USE_ELERO_COVER
  for (auto *cover : covers_) cover->cancel_pending();
#endif
}

void Elero::loop() {
#ifdef USE_ESP32
  // ─── Core 1: Drain FreeRTOS queues from RF task, run ESPHome dispatch ──────

  // 1. Drain TX completion results first so CommandSender timeouts don't sit
  // behind slow RX/logging work on the main loop.
  TxResult result{};
  while (xQueueReceive(this->tx_done_queue_handle_, &result, 0) == pdPASS) {
    if (result.success) {
      this->stat_tx_success_++;
    } else {
      this->stat_tx_fail_++;
    }
    ESP_LOGD(TAG_RF, "TX_RESULT t=%lu radio_success=%u raw=%s",
             static_cast<unsigned long>(result.timestamp_ms), result.success,
             format_hex_pretty(result.raw, result.raw_len).c_str());
    if (result.client != nullptr) {
      result.client->complete_if_current(result.generation, result.success);
    }
  }

  // 2. Drain decoded RX packets from RF task
  RfPacketInfo pkt{};
  while (xQueueReceive(this->rx_queue_handle_, &pkt, 0) == pdPASS) {
    this->dispatch_packet(pkt);
  }

  if (this->diagnostic_reported_epoch_ != this->diagnostic_epoch_.load() && this->diagnostic_ready()) {
    this->diagnostic_reported_epoch_ = this->diagnostic_epoch_.load();
    this->log_diagnostics();
  }

  if (this->driver_->failed()) {
    if (!this->status_has_error()) {
      this->status_set_error();
      this->cancel_pending_();
    }
  } else if (this->status_has_error()) {
    this->status_clear_error();
  }

#ifdef USE_ELERO_COVER
  const uint32_t now = millis();
  for (auto *cover : covers_) cover->tick(now);
#endif
  this->publish_stats_();
#endif
}

// ─── decode_fifo_packets_: parse multiple packets from raw FIFO buffer ───────
void Elero::decode_fifo_packets_(size_t fifo_count, int32_t offset_hz) {
  this->stat_fifo_reads_.fetch_add(1, std::memory_order_relaxed);
  this->stat_fifo_bytes_.fetch_add(fifo_count, std::memory_order_relaxed);
#ifdef USE_ESP32
  int64_t drain_start_us = esp_timer_get_time();
#endif

  // Log raw bytes at VERBOSE level for analysis
  ESP_LOGV(TAG, "RAW RX %d bytes: %s", static_cast<int>(fifo_count),
           format_hex_pretty(this->msg_rx_, fifo_count).c_str());

  // Parse multiple packets from the buffer
  size_t offset = 0;
  int pkt_count = 0;
  while (offset < fifo_count) {
    // Need at least PACKET_TOTAL_OVERHEAD bytes for the smallest valid packet
    if (offset + packet::PACKET_TOTAL_OVERHEAD > fifo_count) {
      this->stat_rx_incomplete_.fetch_add(1, std::memory_order_relaxed);
      this->stat_rx_tail_bytes_.fetch_add(fifo_count - offset, std::memory_order_relaxed);
      ESP_LOGV(TAG_RF, "RX_TAIL t=%lu offset=%u have=%u raw=%s",
               static_cast<unsigned long>(millis()), static_cast<unsigned>(offset),
               static_cast<unsigned>(fifo_count - offset),
               format_hex_pretty(this->msg_rx_ + offset, fifo_count - offset).c_str());
      break;
    }

    uint8_t pkt_len = this->msg_rx_[offset + packet::pkt_offset::LENGTH];
    size_t total = static_cast<size_t>(pkt_len) + packet::PACKET_TOTAL_OVERHEAD;

    // Incomplete packet at end of buffer
    if (offset + total > fifo_count) {
      this->stat_rx_incomplete_.fetch_add(1, std::memory_order_relaxed);
      this->stat_rx_tail_bytes_.fetch_add(fifo_count - offset, std::memory_order_relaxed);
      ESP_LOGV(TAG, "Incomplete packet at offset %d: need %d bytes, have %d",
               static_cast<int>(offset), static_cast<int>(total),
               static_cast<int>(fifo_count - offset));
      break;
    }

    this->stat_rx_frames_.fetch_add(1, std::memory_order_relaxed);
    auto pkt = this->decode_packet(this->msg_rx_ + offset, total);
    if (pkt) {
#ifdef USE_ESP32
      // A single sync sample cannot be assigned to a multi-frame drain.
      if (total == fifo_count) pkt->offset_hz = offset_hz;
      if (xQueueSend(this->rx_queue_handle_, &(*pkt), 0) != pdPASS) {
        ESP_LOGW(TAG, "RX queue full, dropping packet cnt=%d", pkt->cnt);
        this->stat_rx_drops_.fetch_add(1, std::memory_order_relaxed);
      }
#endif
      ++pkt_count;
    }

    offset += total;
  }

  if (pkt_count > 1) {
    ESP_LOGD(TAG, "Decoded %d packets from single FIFO read (%d bytes)", pkt_count, static_cast<int>(fifo_count));
  }

#ifdef USE_ESP32
  if (pkt_count > 0) {
    int64_t drain_us = esp_timer_get_time() - drain_start_us;
    ESP_LOGD(TAG, "decode_fifo: %d pkt(s), %d bytes, %lldus", pkt_count, static_cast<int>(fifo_count), drain_us);
  }
#endif
}

// ─── ISR: route IRQ to correct flag based on radio mode ─────────────────────
void IRAM_ATTR Elero::interrupt(Elero *arg) {
  // GDO0 fires for both RX (packet received) and TX (transmission complete).
  // Route to the correct flag based on current half-duplex mode.
  const bool tx = arg->driver_ && arg->driver_->mode() == RadioMode::TX;
  if (arg->capture_sync_.load(std::memory_order_relaxed) && arg->irq_isr_pin_.digital_read()) {
    if (tx) return;  // TX sync is not TX completion.
    arg->rx_sync_.store(true, std::memory_order_release);
  } else if (tx) {
    arg->tx_done_.store(true, std::memory_order_release);
  } else {
    arg->stat_rx_irqs_.fetch_add(1, std::memory_order_relaxed);
    arg->rx_ready_.store(true, std::memory_order_release);
  }

#ifdef USE_ESP32
  // Wake even when the RF task is blocked on a long idle deadline.
  if (arg->rf_task_handle_ != nullptr) {
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(arg->rf_task_handle_, &woken);
    portYIELD_FROM_ISR(woken);
  }
#endif
}

void Elero::dump_config() {
  ESP_LOGCONFIG(TAG, "Elero RF:");
  ESP_LOGCONFIG(TAG, "  Version: %s", this->version_);
  LOG_PIN("  IRQ Pin: ", this->irq_pin_);
  if (this->driver_) {
    this->driver_->dump_config();
  }
  ESP_LOGCONFIG(TAG, "  Covers: %u", static_cast<unsigned>(covers_.size()));
}

void Elero::setup() {
  ESP_LOGI(TAG, "Setting up Elero Component...");

  // Initialize radio driver
  if (this->driver_ == nullptr) {
    ESP_LOGE(TAG, "No radio driver configured");
    this->mark_failed();
    return;
  }

  // Pass ISR flags to driver and initialize
  this->driver_->set_irq_pin(this->irq_pin_);
  this->driver_->set_irq_flags(&this->rx_ready_, &this->tx_done_);
  if (!this->driver_->init()) {
    ESP_LOGE(TAG, "Radio driver initialization failed");
    this->mark_failed();
    return;
  }

  // Setup IRQ pin and attach interrupt
  this->irq_pin_->setup();
  this->irq_isr_pin_ = this->irq_pin_->to_isr();
  this->irq_pin_->attach_interrupt(Elero::interrupt, this, gpio::INTERRUPT_FALLING_EDGE);

  // Discard any flags raised before the receiver was ready.
  this->rx_ready_.store(false, std::memory_order_release);
  this->tx_done_.store(false, std::memory_order_release);
  this->driver_->recover();  // Clears hardware IRQ flags + re-enters RX

#ifdef USE_ESP32
  // ─── Create FreeRTOS queues and spawn RF task on Core 0 ────────────────────
  this->rx_queue_handle_ = xQueueCreate(32, sizeof(RfPacketInfo));
  this->tx_queue_handle_ = xQueueCreate(8, sizeof(RfTaskRequest));
  this->tx_done_queue_handle_ = xQueueCreate(8, sizeof(TxResult));

  if (this->rx_queue_handle_ == nullptr ||
      this->tx_queue_handle_ == nullptr ||
      this->tx_done_queue_handle_ == nullptr) {
    ESP_LOGE(TAG, "Failed to create FreeRTOS queues (heap exhausted?)");
    this->mark_failed();
    return;
  }

  BaseType_t task_created = xTaskCreatePinnedToCore(
      rf_task_func_,         // Task function
      "elero_rf",            // Name (for debugging)
      4096,                  // Stack size (bytes)
      this,                  // Parameter
      5,                     // Priority (above default ESPHome loop)
      &this->rf_task_handle_,  // Handle
      0                      // Core 0 (ESPHome runs on Core 1)
  );
  if (task_created != pdPASS) {
    ESP_LOGE(TAG, "Failed to create RF task (heap exhausted?)");
    this->mark_failed();
    return;
  }
  ESP_LOGI(TAG, "RF task started on Core 0 (priority 5, stack 4096)");
#endif
}

// ─── RF Task: Core 0 dedicated radio controller ─────────────────────────────
// Owns all SPI access after setup(). Communicates with main loop via FreeRTOS
// queues. Notifications are wakeups only; flags and queues retain the work.
#ifdef USE_ESP32
void Elero::rf_task_func_(void *arg) {
  auto *self = static_cast<Elero *>(arg);
  uint32_t last_stack_check_ms = 0;
  // Register before the first feed, even if this task preempts setup().
  const bool watched = esp_task_wdt_add(nullptr) == ESP_OK;
  if (!watched) ESP_LOGW(TAG_RF, "RF task watchdog registration failed");
  constexpr uint32_t FEED_MS = CONFIG_ESP_TASK_WDT_TIMEOUT_S * 500U;
  uint32_t previous_loop_ms = millis();
  bool tx_in_progress = false;
  int32_t offset_hz = INT32_MIN;
  RfTaskRequest req{};
  packet::button::Burst burst{};
  auto finish_frame = [&](bool success) {
    const uint32_t done = millis();
    tx_in_progress = false;
    burst.finish_frame(success, done);
    self->stat_tx_completed_.fetch_add(1, std::memory_order_relaxed);
    TxResult result{req.client, success};
    result.generation = req.generation;
    result.timestamp_ms = done;
    result.raw_len = std::min<size_t>(sizeof(result.raw), self->msg_tx_[0] + 1U);
    memcpy(result.raw, self->msg_tx_, result.raw_len);
    if (xQueueSend(self->tx_done_queue_handle_, &result, 0) != pdPASS)
      ESP_LOGE(TAG_RF, "tx_done_queue full, dropping TX completion");
  };

  for (;;) {
    if (self->driver_->failed()) {
      // A failed SRES leaves the IRQ masked. Do not replay old commands
      // when the bus returns. Retry only on the normal health deadline.
      burst.remaining = 0;
      if (watched) esp_task_wdt_reset();
      const uint32_t remaining = self->driver_->next_health_ms(millis());
      if (remaining == 0) {
        xQueueReset(self->tx_queue_handle_);
        self->driver_->recover();
      } else {
        const auto sleep_ms = std::min(FEED_MS, remaining);
        ulTaskNotifyTake(pdTRUE, std::max<TickType_t>(1, pdMS_TO_TICKS(sleep_ms)));
      }
      previous_loop_ms = millis();
      continue;
    }

    uint32_t now = millis();
    const uint32_t gap = now - previous_loop_ms;
    previous_loop_ms = now;
    if (gap > self->max_rf_gap_ms_.load(std::memory_order_relaxed))
      self->max_rf_gap_ms_.store(gap, std::memory_order_relaxed);

    // GDO0 rises after sync and falls at EOP. The live demodulator estimate
    // must be sampled before EOP. SPI stays on this task, never in the ISR.
    if (self->rx_sync_.exchange(false, std::memory_order_acquire)) {
      offset_hz = INT32_MIN;
      if (!tx_in_progress) self->driver_->read_rx_offset(offset_hz);
    }

    if (!tx_in_progress && !burst.remaining && xQueueReceive(self->tx_queue_handle_, &req, 0) == pdPASS) {
      const uint32_t queued_us = static_cast<uint32_t>(esp_timer_get_time()) - req.queued_us;
      if (queued_us > self->max_queue_us_.load(std::memory_order_relaxed))
        self->max_queue_us_.store(queued_us, std::memory_order_relaxed);
      burst = {req.packets, now, 0};
    }

    // One immutable request owns all repeats. Recheck cancellation on every
    // wakeup, including STOP or listen-only mode during the inter-frame gap.
    if (!tx_in_progress && burst.remaining) {
      const uint32_t epoch = self->diagnostic_epoch_.load();
      const bool current = !req.client || req.client->generation() == req.generation;
      const unsigned mode = epoch & 3U;
      const bool allowed = mode == 0 || (mode == 2 && req.type == RfTaskRequest::Type::TX && req.cmd.diagnostic);
      if (!current || !allowed || req.diagnostic_epoch != epoch) {
        self->stat_tx_cancelled_.fetch_add(burst.remaining, std::memory_order_relaxed);
        burst.remaining = 0;
      } else if (burst.wait_ms(now) == 0 && !self->driver_->defer_tx(now)) {
        if (req.type == RfTaskRequest::Type::REINIT_FREQ) {
          burst.remaining = 0;
          self->rx_ready_.store(false, std::memory_order_release);
          self->tx_done_.store(false, std::memory_order_release);
          self->freq2_.store(req.freq.f2);
          self->freq1_.store(req.freq.f1);
          self->freq0_.store(req.freq.f0);
          self->driver_->set_frequency_regs(req.freq.f2, req.freq.f1, req.freq.f0);
        } else {
          packet::build_tx_packet(req.cmd, self->msg_tx_);
          self->stat_tx_attempts_.fetch_add(1, std::memory_order_relaxed);
          offset_hz = INT32_MIN;
          burst.started_ms = millis();
          tx_in_progress = self->driver_->load_and_transmit(self->msg_tx_, self->msg_tx_[0] + 1);
          if (!tx_in_progress) finish_frame(false);
        }
      }
    }

    if (tx_in_progress) {
      const auto result = self->driver_->poll_tx();
      if (result != TxPollResult::PENDING) finish_frame(result == TxPollResult::SUCCESS);
    }

    // 3. Drain FIFO if GDO0 interrupt fired (RX mode only — has_data guards this)
    if (self->driver_->has_data()) {
      // Clear RX flag
      self->rx_ready_.store(false, std::memory_order_release);
      // Read FIFO bytes from driver
      size_t count = self->driver_->read_fifo(self->msg_rx_, sizeof(self->msg_rx_));
      if (count > 0) {
        // Parse packets from buffer (same multi-packet logic as before)
        self->decode_fifo_packets_(count, offset_hz);
      }
      offset_hz = INT32_MIN;
    }

    // An in-flight frame may finish after a mode request. A window starts only
    // after it finishes and older queued work has been cancelled.
    const uint32_t epoch = self->diagnostic_epoch_.load();
    if (self->diagnostic_applied_epoch_.load() != epoch && !burst.remaining &&
        uxQueueMessagesWaiting(self->tx_queue_handle_) == 0) {
      // Only CC1101 diagnostic windows need sync interrupts. Normal control
      // retains the original falling-edge-only IRQ and no extra SPI reads.
      const bool capture = (epoch & 3U) != 0;
      if (capture != self->capture_sync_.load()) {
        const auto pin = static_cast<gpio_num_t>(self->irq_pin_->get_pin());
        const auto end = self->irq_pin_->is_inverted() ? GPIO_INTR_POSEDGE : GPIO_INTR_NEGEDGE;
        if (capture) self->capture_sync_.store(true);
        if (gpio_set_intr_type(pin, capture ? GPIO_INTR_ANYEDGE : end) != ESP_OK) {
          if (capture) self->capture_sync_.store(false);
          ESP_LOGW(TAG_RF, "Could not switch RX sync interrupt");
        } else if (!capture) {
          self->capture_sync_.store(false);
        }
        offset_hz = INT32_MIN;
      }
      self->diagnostic_applied_epoch_.store(epoch);
    }

    // 4. Radio health check (only when idle, including short fault probes)
    if (!tx_in_progress) {
      auto health = self->driver_->check_health();
      switch (health) {
        case RadioHealth::OK:
          break;
        case RadioHealth::FIFO_OVERFLOW:
        case RadioHealth::STUCK:
        case RadioHealth::UNRECOVERABLE:
          self->driver_->recover();
          break;
      }
    }

    // 5. Stack watermark check (development aid, every 30s)
    now = millis();
    if (now - last_stack_check_ms > 30000) {
      last_stack_check_ms = now;
      ESP_LOGV(TAG, "RF task stack HWM: %u bytes free",
               static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr) * sizeof(StackType_t)));
    }

    if (watched) esp_task_wdt_reset();

    // A watchdog drain can synthesize RX work without an ISR. Notifications can
    // also coalesce while a previous TX is active. Never park with work pending.
    if (!tx_in_progress && self->driver_->has_data()) continue;
    if (!burst.remaining && uxQueueMessagesWaiting(self->tx_queue_handle_) != 0) continue;
    const uint32_t before = millis();
    uint32_t wait_ms = std::min(FEED_MS, self->driver_->next_health_ms(before));
    if (tx_in_progress) wait_ms = 1U;
    else if (burst.remaining) wait_ms = std::min(wait_ms, std::max<uint32_t>(1, burst.wait_ms(before)));
    if (wait_ms == 0) continue;
    // A notify between the queue check and this call remains pending in FreeRTOS.
    const auto notified = ulTaskNotifyTake(pdTRUE, std::max<TickType_t>(1, pdMS_TO_TICKS(wait_ms)));
    // Exclude scheduled inter-frame and idle sleeps, retaining late wakeups.
    if (!tx_in_progress) previous_loop_ms += std::min(wait_ms, uint32_t(millis() - before));
    if (!burst.remaining) {
      auto &counter = notified ? self->idle_notifies_ : self->idle_timeouts_;
      counter.fetch_add(1, std::memory_order_relaxed);
    }
  }
}

bool Elero::enqueue_rf_(RfTaskRequest &req) {
  if (!this->rf_task_handle_) return false;
  req.queued_us = static_cast<uint32_t>(esp_timer_get_time());
  if (xQueueSend(this->tx_queue_handle_, &req, 0) != pdPASS) return false;
  xTaskNotifyGive(this->rf_task_handle_);
  return true;
}
#endif

void Elero::reinit_frequency(uint8_t freq2, uint8_t freq1, uint8_t freq0) {
#ifdef USE_ESP32
  if (this->diagnostic_mode() != 0 || !this->diagnostic_ready()) {
    ESP_LOGW(TAG_RF, "Frequency change blocked during diagnostic isolation");
    return;
  }
  // Post frequency change request to RF task (all SPI happens on Core 0)
  RfTaskRequest req{};
  req.type = RfTaskRequest::Type::REINIT_FREQ;
  req.diagnostic_epoch = this->diagnostic_epoch_.load();
  req.freq = {freq2, freq1, freq0};
  if (!this->enqueue_rf_(req)) {
    ESP_LOGW(TAG, "Frequency change failed: tx_queue full");
    return;
  }

  // Update atomic copies for get_freq*() accessors (immediate visibility on Core 1)
  this->freq2_.store(freq2);
  this->freq1_.store(freq1);
  this->freq0_.store(freq0);
  ESP_LOGI(TAG, "Frequency change queued: freq2=0x%02x freq1=0x%02x freq0=0x%02x", freq2, freq1, freq0);
#endif
}

bool Elero::request_tx(CommandSender *client, const packet::TxParams &cmd, uint8_t packets) {
#ifdef USE_ESP32
  if (!this->diagnostic_tx_allowed(cmd.diagnostic)) return false;
  if (!packets || packets > packet::button::PACKETS) return false;
  ESP_LOGD(TAG_RF, "TX_REQUEST src=0x%06lx ch=%u cmd=0x%02x type=0x%02x cnt=%u",
           static_cast<unsigned long>(cmd.src_addr), cmd.channel, cmd.command, cmd.type, cmd.counter);

  // Post to RF task queue (non-blocking, no SPI)
  RfTaskRequest req{};
  req.type = RfTaskRequest::Type::TX;
  req.cmd = cmd;
  req.client = client;
  req.generation = client ? client->generation() : 0;
  req.packets = packets;
  req.diagnostic_epoch = this->diagnostic_epoch_.load();
  return this->enqueue_rf_(req);
#else
  return false;
#endif
}

// ─── decode_packet: fast path — pure decoding, no side effects ───────────────
optional<RfPacketInfo> Elero::decode_packet(const uint8_t *buf, size_t buf_len) {
  using namespace packet;

  // Use the existing pure parse_packet() function
  ParseResult r = parse_packet(buf, buf_len);
  if (!r.valid) {
    this->stat_rx_rejected_.fetch_add(1, std::memory_order_relaxed);
    if (r.reject_reason == ParseResult::BAD_CRC)
      this->stat_rx_bad_crc_.fetch_add(1, std::memory_order_relaxed);
    if (r.reject_reason) {
      ESP_LOGV(TAG, "Packet rejected: %s", r.reject_reason);
    }
    return {};
  }
  // Build RfPacketInfo
  RfPacketInfo pkt{};
  pkt.timestamp_ms = millis();
  pkt.src = r.src_addr;
  pkt.dst = r.dst_addr;
  pkt.dests_len = r.dests_len;
  pkt.channel = r.channel;
  pkt.type = r.type;
  pkt.type2 = r.type2;
  pkt.command = r.command;
  pkt.state = r.state;
  pkt.cnt = r.counter;
  pkt.rssi = r.rssi;
  pkt.lqi = r.lqi;
  pkt.crc_ok = (r.crc_ok != 0);
  pkt.hop = r.hop;

  // Preserve raw bytes for RF diagnostics
  size_t raw_total = static_cast<size_t>(r.length) + PACKET_TOTAL_OVERHEAD;
  pkt.raw_len = (raw_total <= CC1101_FIFO_LENGTH) ? static_cast<uint8_t>(raw_total) : CC1101_FIFO_LENGTH;
  memcpy(pkt.raw, buf, pkt.raw_len);

  return pkt;
}

// ─── dispatch_packet: slow path — logging and cover updates ─────────────────
void Elero::dispatch_packet(const RfPacketInfo &pkt) {
  using namespace packet;

  ESP_LOGD(TAG_RF, "RX src=0x%06x dst=0x%06x type=0x%02x cmd=0x%02x state=0x%02x cnt=%u",
           static_cast<unsigned>(pkt.src), static_cast<unsigned>(pkt.dst), pkt.type, pkt.command, pkt.state, pkt.cnt);

  ESP_LOGV(TAG_RF, "RX_META t=%lu ch=%u type2=0x%02x hop=0x%02x rssi=%.1f crc=%u raw=%s",
           static_cast<unsigned long>(pkt.timestamp_ms), pkt.channel, pkt.type2, pkt.hop,
           pkt.rssi, pkt.crc_ok, format_hex_pretty(pkt.raw, pkt.raw_len).c_str());

  if (pkt.offset_hz != INT32_MIN)
    ESP_LOGV(TAG_RF, "RX_OFFSET t=%lu estimate_hz=%ld", static_cast<unsigned long>(pkt.timestamp_ms),
             static_cast<long>(pkt.offset_hz));

  // The FIFO parser already validated all offsets. Avoid decoding the block twice.
  ESP_LOGV(TAG_RF, "RX_ROUTE t=%lu bwd=%06lx fwd=%06lx dest_count=%u dest_width=%u dests=%s",
           static_cast<unsigned long>(pkt.timestamp_ms),
           static_cast<unsigned long>(extract_addr(pkt.raw + pkt_offset::BWD_ADDR)),
           static_cast<unsigned long>(extract_addr(pkt.raw + pkt_offset::FWD_ADDR)),
           pkt.raw[pkt_offset::NUM_DESTS], static_cast<unsigned>(destination_width(pkt.type)),
           format_hex_pretty(pkt.raw + pkt_offset::FIRST_DEST,
                             pkt.dests_len).c_str());

#ifdef USE_ELERO_COVER
  for (auto *cover : covers_) cover->on_packet(pkt);
#endif

#ifdef USE_ESP32
  // Update stats counters (Core 1 only)
  this->stat_rx_packets_++;
  this->stat_last_rx_ms_ = pkt.timestamp_ms;
#endif
}

bool Elero::diagnostic_ready() const {
#ifdef USE_ESP32
  return this->driver_ && !this->driver_->failed() &&
         this->diagnostic_applied_epoch_.load() == this->diagnostic_epoch_.load() &&
         this->tx_done_queue_handle_ != nullptr && uxQueueMessagesWaiting(this->tx_done_queue_handle_) == 0;
#else
  return false;
#endif
}

bool Elero::diagnostic_tx_allowed(bool explicit_probe) const {
  const int mode = this->diagnostic_mode();
  return this->diagnostic_ready() && (mode == 0 || (mode == 2 && explicit_probe));
}

bool Elero::set_diagnostic_mode(int mode) {
  if (mode < 0 || mode > 2) {
    ESP_LOGW(TAG_RF, "Invalid diagnostic mode %d; expected 0, 1 or 2", mode);
    return false;
  }
  const uint32_t epoch = ((this->diagnostic_epoch_.load() & ~3U) + 4U) | static_cast<uint32_t>(mode);
  this->diagnostic_epoch_.store(epoch);
#ifdef USE_ESP32
  if (this->rf_task_handle_) xTaskNotifyGive(this->rf_task_handle_);
#endif
  this->cancel_pending_();
  ESP_LOGI(TAG_RF, "DIAG_REQUEST t=%lu mode=%d epoch=%lu; waiting for in-flight TX",
           static_cast<unsigned long>(millis()), mode, static_cast<unsigned long>(epoch >> 2));
  return true;
}

void Elero::log_diagnostics() const {
  ESP_LOGI(TAG_RF, "DIAG_RF max_gap_ms=%u max_queue_us=%u idle_notify=%u idle_timeout=%u",
           unsigned(this->max_rf_gap_ms_.load()), unsigned(this->max_queue_us_.load()),
           unsigned(this->idle_notifies_.load()), unsigned(this->idle_timeouts_.load()));
  if (this->driver_) this->driver_->log_diagnostics();
  ESP_LOGI(TAG_RF, "DIAG t=%lu mode=%d ready=%u epoch=%lu attempts=%lu completed=%lu cancelled=%lu",
           static_cast<unsigned long>(millis()), this->diagnostic_mode(), this->diagnostic_ready(),
           static_cast<unsigned long>(this->diagnostic_epoch_.load() >> 2),
           static_cast<unsigned long>(this->stat_tx_attempts_.load()),
           static_cast<unsigned long>(this->stat_tx_completed_.load()),
           static_cast<unsigned long>(this->stat_tx_cancelled_.load()));
  ESP_LOGI(TAG_RF, "DIAG_RX irq=%lu reads=%lu bytes=%lu frames=%lu incomplete=%lu tail_bytes=%lu rejected=%lu bad_crc=%lu queue_drop=%lu",
           static_cast<unsigned long>(this->stat_rx_irqs_.load()),
           static_cast<unsigned long>(this->stat_fifo_reads_.load()),
           static_cast<unsigned long>(this->stat_fifo_bytes_.load()),
           static_cast<unsigned long>(this->stat_rx_frames_.load()),
           static_cast<unsigned long>(this->stat_rx_incomplete_.load()),
           static_cast<unsigned long>(this->stat_rx_tail_bytes_.load()),
           static_cast<unsigned long>(this->stat_rx_rejected_.load()),
           static_cast<unsigned long>(this->stat_rx_bad_crc_.load()),
           static_cast<unsigned long>(this->stat_rx_drops_.load()));
}

// ─── RF Stats Publishing ──────────────────────────────────────────────────────
void Elero::publish_stats_() {
#ifdef USE_SENSOR
  uint32_t now = millis();
  if (now - this->last_stats_publish_ms_ < 30000)
    return;
  this->last_stats_publish_ms_ = now;

  ESP_LOGD(TAG_RF, "STATS t=%lu tx_ok=%lu tx_fail=%lu rx=%lu rx_drop=%lu fifo_overflow=%lu watchdog=%lu max_gap_ms=%lu last_rx_age=%lu",
           static_cast<unsigned long>(now), static_cast<unsigned long>(this->stat_tx_success_),
           static_cast<unsigned long>(this->stat_tx_fail_), static_cast<unsigned long>(this->stat_rx_packets_),
           static_cast<unsigned long>(this->stat_rx_drops_.load(std::memory_order_relaxed)),
           static_cast<unsigned long>(this->diagnostic_fifo_overflows()),
           static_cast<unsigned long>(this->diagnostic_watchdog_recoveries()),
           static_cast<unsigned long>(this->max_rf_gap_ms_.load(std::memory_order_relaxed)),
           static_cast<unsigned long>(this->stat_last_rx_ms_ ? now - this->stat_last_rx_ms_ : 0));

  if (this->stats_tx_success_)
    this->stats_tx_success_->publish_state(this->stat_tx_success_);
  if (this->stats_tx_fail_)
    this->stats_tx_fail_->publish_state(this->stat_tx_fail_);
  if (this->stats_rx_packets_)
    this->stats_rx_packets_->publish_state(this->stat_rx_packets_);
  if (this->stats_rx_drops_)
    this->stats_rx_drops_->publish_state(this->stat_rx_drops_.load(std::memory_order_relaxed));
  if (this->stats_last_rx_age_)
    this->stats_last_rx_age_->publish_state(this->stat_last_rx_ms_ > 0 ? static_cast<float>(now - this->stat_last_rx_ms_) : -1.0f);
#endif
}

}  // namespace elero
}  // namespace esphome
