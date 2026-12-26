#pragma once

#include <atomic>
#include <cstdint>

namespace esphome::elero {

/// Interface for components that want to transmit via the Elero hub.
///
/// Components that need to send RF commands implement this interface to receive
/// asynchronous TX completion notifications. This enables non-blocking transmission
/// where the hub arbitrates access to the shared CC1101 radio.
///
/// Ownership model:
/// - A TxClient calls Elero::request_tx() to request transmission
/// - If granted (returns true), the client becomes the "owner" of the TX
/// - The hub reports each completed frame in order; failure ends a burst.
/// - Cancellation invalidates both unsent repeats and late callbacks.
///
/// Thread safety:
/// - Only the generation is read across cores. Callbacks run on the main loop.
/// - Callbacks are never called from ISR context
/// - Re-entrancy: on_tx_complete() may call request_tx() for a new transmission
class TxClient {
 public:
  virtual ~TxClient() = default;

  // Non-copyable, non-movable (prevent slicing, pointers are used for callbacks)
  TxClient(const TxClient &) = delete;
  TxClient &operator=(const TxClient &) = delete;
  TxClient(TxClient &&) = delete;
  TxClient &operator=(TxClient &&) = delete;

  uint32_t generation() const { return generation_.load(); }

  /// A frame already on air can finish after STOP has taken ownership.
  void complete_if_current(uint32_t generation, bool success) {
    if (generation == this->generation()) this->on_tx_complete(success);
  }

  virtual void on_tx_complete(bool success) = 0;

 protected:
  // Only derived classes can construct
  TxClient() = default;
  void cancel_pending() { ++this->generation_; }

 private:
  std::atomic<uint32_t> generation_{0};
};

}  // namespace esphome::elero
