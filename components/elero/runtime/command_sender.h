#pragma once

#include "../protocol/packet.h"
#include "esphome/core/hal.h"
#include <atomic>
#include "esphome/core/log.h"
#include <queue>

namespace esphome {
namespace elero {

/// Non-blocking command queue and transmission logic for Elero Raffstore commands.
///
/// One counter per logical command, shared across every repeat in its burst.
///
/// State machine:
///   IDLE ──enqueue()──▶ WAIT_DELAY ──request_tx()──▶ TX_PENDING
///                           ▲                            │
///                           └────on_tx_complete()────────┘
class CommandSender {
 public:
  enum class State : uint8_t {
    IDLE,
    WAIT_DELAY,
    TX_PENDING,
  };

  static constexpr uint32_t TX_PENDING_TIMEOUT_MS = packet::timing::TX_PENDING_TIMEOUT;

  explicit CommandSender(uint8_t counter = 1) { command_.counter = counter; }

  // The RF task only reads generation. All queue mutations run on the main loop.
  uint32_t generation() const { return generation_.load(); }
  void complete_if_current(uint32_t generation, bool success) {
    if (generation == this->generation())
      on_tx_complete(success);
  }

  template <typename Hub>
  void process_queue(uint32_t now, Hub *parent, const char *tag) {
    this->log_tag_ = tag;

    switch (this->state_) {
      case State::IDLE:
        if (this->command_queue_.empty()) {
          return;
        }
        this->next_attempt_ms_ = now;
        this->state_ = State::WAIT_DELAY;
        [[fallthrough]];

      case State::WAIT_DELAY:
        if (!this->time_reached_(now, this->next_attempt_ms_)) {
          return;
        }

        if (this->command_queue_.empty()) {
          this->state_ = State::IDLE;
          return;
        }

        {
          const uint8_t counter = command_.counter;
          command_ = command_queue_.front().encoding;
          command_.counter = counter;
        }

        // The RF task owns repeat timing. Only submit unsent frames after a failure.
        if (parent->request_tx(this, this->command_, this->command_queue_.front().packets - this->send_packets_)) {
          this->state_ = State::TX_PENDING;
          this->tx_start_time_ = now;
          ESP_LOGD(tag, "TX queued to radio for 0x%06x cmd=0x%02x, packet %d/%d",
                   static_cast<unsigned>(this->command_.dst_addr), this->command_.command, this->send_packets_ + 1,
                   this->command_queue_.front().packets);
        } else {
          ESP_LOGVV(tag, "Radio busy for 0x%06x, will retry", static_cast<unsigned>(this->command_.dst_addr));
        }
        break;

      case State::TX_PENDING:
        if ((now - this->tx_start_time_) > TX_PENDING_TIMEOUT_MS) {
          ++generation_;
          ESP_LOGW(tag, "TX_PENDING timeout for 0x%06x after %ums, treating as failure",
                   static_cast<unsigned>(this->command_.dst_addr), static_cast<unsigned>(TX_PENDING_TIMEOUT_MS));
          ++this->send_retries_;
          if (this->send_retries_ > packet::limits::SEND_RETRIES) {
            ESP_LOGE(tag, "Max retries for 0x%06x after timeout, dropping command 0x%02x",
                     static_cast<unsigned>(this->command_.dst_addr), this->command_.command);
            this->advance_queue_();
          } else {
            uint32_t backoff_ms = this->calculate_backoff_ms_();
            this->next_attempt_ms_ = now + backoff_ms;
            this->state_ = State::WAIT_DELAY;
          }
        }
        break;
    }
  }

  void on_tx_complete(bool success) {
    if (this->state_ != State::TX_PENDING) {
      ESP_LOGD(this->log_tag_, "Ignoring stale on_tx_complete for 0x%06x (state=%d, success=%d)",
               static_cast<unsigned>(this->command_.dst_addr), static_cast<int>(this->state_), success);
      return;
    }

    uint32_t now = millis();
    this->last_tx_time_ = now;

    if (success) {
      this->send_retries_ = 0;
      ++this->send_packets_;

      uint8_t target_packets =
          this->command_queue_.empty() ? packet::button::PACKETS : this->command_queue_.front().packets;
      if (this->send_packets_ >= target_packets) {
        ESP_LOGD(this->log_tag_,
                 "Command 0x%02x to 0x%06x RF burst complete (%d packets); motor acceptance unconfirmed",
                 this->command_.command, static_cast<unsigned>(this->command_.dst_addr), this->send_packets_);
        this->advance_queue_();
      }
    } else {
      ++this->send_retries_;
      ESP_LOGD(this->log_tag_, "TX retry %d/%d for 0x%06x", this->send_retries_, packet::limits::SEND_RETRIES,
               static_cast<unsigned>(this->command_.dst_addr));

      if (this->send_retries_ > packet::limits::SEND_RETRIES) {
        ESP_LOGE(this->log_tag_, "Max retries for 0x%06x, dropping command 0x%02x",
                 static_cast<unsigned>(this->command_.dst_addr), this->command_.command);
        this->advance_queue_();
      } else {
        uint32_t backoff_ms = this->calculate_backoff_ms_();
        ESP_LOGD(this->log_tag_, "Backoff %ums before retry", static_cast<unsigned>(backoff_ms));
        this->next_attempt_ms_ = now + backoff_ms;
        this->state_ = State::WAIT_DELAY;
      }
    }
  }

  /// Snapshot explicit framing at enqueue time; later CHECKs cannot overwrite it.
  [[nodiscard]] bool enqueue_encoded(const packet::TxParams &encoding, uint8_t packets) {
    if (!packets || packets > packet::button::PACKETS)
      return false;
    if (this->command_queue_.size() >= packet::limits::MAX_COMMAND_QUEUE) {
      ESP_LOGW("elero.tx", "Command queue full, rejecting encoded command");
      return false;
    }
    command_queue_.push({encoding, packets});
    return true;
  }

  void clear_queue() {
    // STOP can interrupt a burst between frames or during retry backoff.
    if (this->state_ == State::TX_PENDING)
      ++generation_;
    // Once handed to the radio, that counter is spent even if the IRQ was lost.
    if (this->state_ == State::TX_PENDING || this->send_packets_ || this->send_retries_)
      this->increase_counter_();
    this->command_queue_ = std::queue<QueueEntry>{};
    this->send_packets_ = 0;
    this->send_retries_ = 0;
    this->last_tx_time_ = 0;
    this->next_attempt_ms_ = 0;
    this->state_ = State::IDLE;
  }

  State state() const { return this->state_; }
  uint8_t counter() const { return command_.counter; }
  // Each queued command consumes one counter, independent of burst length.
  uint8_t queued_counter() const {
    uint8_t value = counter();
    for (size_t i = 1; i < command_queue_.size(); ++i)
      value = packet::next_counter(value);
    return value;
  }
  void cancel_check() {
    if (!command_queue_.empty() && command_queue_.front().encoding.command == packet::command::CHECK)
      clear_queue();
  }
  bool is_busy() const { return this->state_ != State::IDLE || !this->command_queue_.empty(); }
  size_t queue_size() const { return this->command_queue_.size(); }

 private:
  static bool time_reached_(uint32_t now, uint32_t deadline) { return static_cast<int32_t>(now - deadline) >= 0; }

  uint32_t calculate_backoff_ms_() const {
    uint8_t shift = (this->send_retries_ < 4) ? this->send_retries_ : 3;
    uint32_t backoff_ms = packet::button::INTER_PACKET_MS << shift;
    return (backoff_ms > packet::timing::MAX_BACKOFF_MS) ? packet::timing::MAX_BACKOFF_MS : backoff_ms;
  }

  void advance_queue_() {
    if (!this->command_queue_.empty()) {
      this->command_queue_.pop();
    }
    this->send_packets_ = 0;
    this->send_retries_ = 0;
    this->increase_counter_();
    this->state_ = this->command_queue_.empty() ? State::IDLE : State::WAIT_DELAY;
    if (this->state_ == State::WAIT_DELAY) {
      this->next_attempt_ms_ = this->last_tx_time_ + packet::button::INTER_PACKET_MS;
    }
  }

  void increase_counter_() { this->command_.counter = packet::next_counter(this->command_.counter); }

  struct QueueEntry {
    packet::TxParams encoding;
    uint8_t packets;
  };

  std::atomic<uint32_t> generation_{0};
  packet::TxParams command_{};
  std::queue<QueueEntry> command_queue_;

  State state_{State::IDLE};
  uint32_t last_tx_time_{0};
  uint32_t next_attempt_ms_{0};
  uint32_t tx_start_time_{0};
  uint8_t send_packets_{0};
  uint8_t send_retries_{0};
  const char *log_tag_{"sender"};
};

}  // namespace elero
}  // namespace esphome
