#include "cover.h"
#include "esphome/core/log.h"

namespace esphome::elero {
namespace {
// Keep the log category used by existing ESPHome configurations.
constexpr const char *TAG = "elero.registry";
const char *elero_state_to_string(uint8_t state) {
  switch (state) {
    case packet::state::TOP:
      return "top";
    case packet::state::BOTTOM:
      return "bottom";
    case packet::state::INTERMEDIATE:
      return "intermediate";
    case packet::state::TILT:
      return "tilt";
    case packet::state::BLOCKING:
      return "blocking";
    case packet::state::OVERHEATED:
      return "overheated";
    case packet::state::TIMEOUT:
      return "timeout";
    case packet::state::START_MOVING_UP:
      return "start_moving_up";
    case packet::state::START_MOVING_DOWN:
      return "start_moving_down";
    case packet::state::MOVING_UP:
      return "moving_up";
    case packet::state::MOVING_DOWN:
      return "moving_down";
    case packet::state::STOPPED:
      return "stopped";
    case packet::state::TOP_TILT:
      return "top_tilt";
    case packet::state::BOTTOM_TILT:
      return "bottom_tilt";
    default:
      return "unknown";
  }
}

}  // namespace

void YamlCover::setup() {
  const auto now = millis();
  checks_.schedule(now, timing_.post_stop_cooldown_ms);
  publish_(now);
}

cover::CoverTraits YamlCover::get_traits() {
  cover::CoverTraits traits;
  traits.set_supports_position(cover_sm::has_position_tracking(timing_));
  traits.set_supports_stop(true);
  traits.set_supports_toggle(true);
  traits.set_is_assumed_state(true);
  return traits;
}

void YamlCover::control(const cover::CoverCall &call) {
  using namespace packet::command;
  if (call.get_stop()) {
    travel_(STOP);
  } else if (call.get_position().has_value()) {
    const float target = *call.get_position();
    if (target >= cover_sm::POSITION_OPEN)
      return travel_(UP);
    if (target <= cover_sm::POSITION_CLOSED || !cover_sm::has_position_tracking(timing_))
      return travel_(DOWN);
    if (!timing_.position_known)
      return;
    travel_(target > cover_sm::position(state_, millis(), timing_) ? UP : DOWN, target);
  } else if (call.get_tilt().has_value()) {
    const float tilt = *call.get_tilt();
    if (tilt == 0.0f || tilt == 1.0f)
      tilt_step(tilt == 1.0f);
  } else if (call.get_toggle().has_value()) {
    if (cover_sm::is_moving(state_))
      return travel_(STOP);
    const bool closed = cover_sm::position(state_, millis(), timing_) <= cover_sm::POSITION_CLOSED;
    travel_(closed || last_direction_ == cover_sm::Operation::CLOSING ? UP : DOWN);
  }
}

void YamlCover::travel_(uint8_t command, float target) {
  if (!hub_->normal_control_enabled())
    return;
  const bool stop = command == packet::command::STOP;
  const bool up = command == packet::command::UP;
  if (stop)
    sender_.clear_queue();
  else
    sender_.cancel_check();
  const auto &action = stop ? profile_.stop : up ? profile_.up : profile_.down;
  if (!sender_.enqueue_encoded(profile_.encode(action), action.packets))
    return;
  const uint32_t now = millis();
  checks_.control(now, timing_.post_stop_cooldown_ms);
  ESP_LOGD(TAG, "COMMAND t=%lu device=0x%06x action=0x%02x queue=%u", static_cast<unsigned long>(now),
           static_cast<unsigned>(profile_.status_address), action.command, unsigned(sender_.queue_size()));
  if (!stop)
    last_direction_ = up ? cover_sm::Operation::OPENING : cover_sm::Operation::CLOSING;
  state_ = cover_sm::on_command(state_, command, now, timing_);
  target_ = target;
  tilting_ = false;
  confirmed_ = false;
  reason_ = stop ? "stop_queued" : target == cover_sm::NO_TARGET ? "travel_queued" : "position_queued";
  publish_(now);
}

void YamlCover::query_status() {
  // Manual and scheduled queries share the same idle-only path.
  if (!hub_->normal_control_enabled() || sender_.is_busy() || !std::holds_alternative<cover_sm::Idle>(state_))
    return;
  if (sender_.enqueue_encoded(profile_.encode(profile_.check), profile_.check.packets)) {
    checks_.queued(millis(), sender_.counter());
    ESP_LOGD(TAG, "CHECK queued for 0x%06x", static_cast<unsigned>(profile_.status_address));
  }
}

void YamlCover::tilt_step(bool up) {
  if (!hub_->normal_control_enabled() || !profile_.supports_tilt)
    return;
  const auto &action = up ? profile_.tilt_up : profile_.tilt_down;
  sender_.cancel_check();
  if (!sender_.enqueue_encoded(profile_.encode(action), action.packets))
    return;
  checks_.control(millis(), timing_.post_stop_cooldown_ms);
  tilting_ = true;
  reason_ = up ? "tilt_up_queued" : "tilt_down_queued";
  publish_(millis());
}

void YamlCover::cancel_pending() {
  sender_.clear_queue();
  target_ = cover_sm::NO_TARGET;
}

bool YamlCover::debug_send(int command, int type, int type2, int hop, int destination, int payload_1, int payload_2,
                           int packets) {
  if (!hub_ || !hub_->diagnostic_tx_allowed(true)) {
    ESP_LOGW("elero.debug", "Diagnostic TX blocked: listen-only or mode transition");
    return false;
  }
  const auto byte = [](int value) { return value >= 0 && value <= 255; };
  if (!byte(command) || !byte(type2) || !byte(hop) || !byte(payload_1) || !byte(payload_2) ||
      (type != 0x44 && type != 0x69 && type != 0x6a) || destination < 1 || destination > 0xFFFFFF || packets < 1 ||
      packets > 3) {
    ESP_LOGW("elero.debug",
             "Rejected invalid RF parameters (bytes 0..255, type 44/69/6a, address 1..ffffff, packets 1..3)");
    return false;
  }
  // STOP may cancel pending logical work. Other probes must not accumulate.
  if (command == packet::command::STOP)
    sender_.clear_queue();
  else if (sender_.is_busy()) {
    ESP_LOGW("elero.debug", "Rejected: device sender busy; wait for completion");
    return false;
  }
  packet::TxParams encoding{};
  encoding.diagnostic = true;
  encoding.src_addr = profile_.remote_address;
  encoding.dst_addr = static_cast<uint32_t>(destination);
  encoding.channel = profile_.channel;
  encoding.type = static_cast<uint8_t>(type);
  encoding.type2 = static_cast<uint8_t>(type2);
  encoding.hop = static_cast<uint8_t>(hop);
  encoding.payload_1 = static_cast<uint8_t>(payload_1);
  encoding.payload_2 = static_cast<uint8_t>(payload_2);
  encoding.command = static_cast<uint8_t>(command);
  if (!sender_.enqueue_encoded(encoding, static_cast<uint8_t>(packets)))
    return false;
  ESP_LOGI(
      "elero.debug",
      "Queued diagnostic burst cmd=0x%02x type=0x%02x packets=%d; configuration unchanged, motor acceptance unknown",
      command, type, packets);
  return true;
}

void YamlCover::on_packet(const RfPacketInfo &frame) {
  const uint32_t now = frame.timestamp_ms;
  if (packet::is_status_packet(frame.type)) {
    if (frame.src != profile_.status_address || checks_.stale(now, frame.channel))
      return;
    using namespace packet::state;
    last_seen_ms_ = now;
    rssi_ = static_cast<int>(frame.rssi);
    raw_state_ = frame.state;
    const bool moving = raw_state_ == MOVING_UP || raw_state_ == MOVING_DOWN || raw_state_ == START_MOVING_UP ||
                        raw_state_ == START_MOVING_DOWN;
    if (!(tilting_ && moving))
      state_ = cover_sm::on_rf_status(state_, raw_state_, now, timing_);
    checks_.schedule(now);
    if (moving) sender_.cancel_check();
    confirmed_ = raw_state_ == TOP || raw_state_ == BOTTOM || raw_state_ == TOP_TILT || raw_state_ == BOTTOM_TILT;
    if (confirmed_)
      timing_.position_known = true;
    reason_ = "rf_status";
  } else {
    const uint8_t command = profile_.observed_command(frame);
    if (command == packet::command::INVALID || recent_.repeated(now, frame.type, frame.cnt, frame.command))
      return;
    // A physical remote command supersedes any queued travel or timed target.
    cancel_pending();
    checks_.control(now, timing_.post_stop_cooldown_ms);
    tilting_ = command == packet::command::TILT;
    if (tilting_) {
      reason_ = "observed_tilt_command";
    } else {
      state_ = cover_sm::on_command(state_, command, now, timing_);
      confirmed_ = false;
      reason_ = "observed_remote_command";
    }
  }
  publish_(now);
}

void YamlCover::tick(uint32_t now) {
  const auto before = state_.index();
  const bool stopping = std::holds_alternative<cover_sm::Stopping>(state_);
  state_ = cover_sm::on_tick(state_, now, timing_);
  const bool changed = state_.index() != before;
  if (changed) {
    // Stopping already includes the three-second cooldown.
    checks_.schedule(now, stopping ? 0 : timing_.post_stop_cooldown_ms);
    confirmed_ = false;
    const auto *idle = std::get_if<cover_sm::Idle>(&state_);
    if (idle && idle->estimated_endpoint) {
      timing_.position_known = true;
      reason_ = "calibrated_timeout";
    } else {
      reason_ = stopping ? "stop_cooldown" : "movement_timeout";
    }
  }

  const bool moving = cover_sm::is_moving(state_);
  if (moving && target_ > cover_sm::POSITION_CLOSED && target_ < cover_sm::POSITION_OPEN) {
    const float pos = cover_sm::position(state_, now, timing_);
    if (std::holds_alternative<cover_sm::Opening>(state_) ? pos >= target_ : pos <= target_)
      travel_(packet::command::STOP);
  }
  if (checks_.due(now, state_) && profile_.check.command == packet::command::CHECK &&
      profile_.check.type == packet::msg_type::COMMAND &&
      profile_.encode(profile_.check).dst_addr == profile_.status_address)
    query_status();
  sender_.process_queue(now, hub_, "elero.cover");
  if (changed || (moving && now - last_published_ms_ >= packet::timing::PUBLISH_THROTTLE_MS))
    publish_(now);
}

void YamlCover::publish_(uint32_t now) {
  const auto op = cover_sm::operation(state_);
  const auto operation = op == cover_sm::Operation::OPENING   ? cover::COVER_OPERATION_OPENING
                         : op == cover_sm::Operation::CLOSING ? cover::COVER_OPERATION_CLOSING
                                                              : cover::COVER_OPERATION_IDLE;
  const bool known = timing_.position_known;
  const float pos = cover_sm::position(state_, now, timing_);
  const int percent = known ? static_cast<int>(pos * 100.0f) : -1;
  const bool endpoint =
      (pos == cover_sm::POSITION_OPEN && (raw_state_ == packet::state::TOP || raw_state_ == packet::state::TOP_TILT)) ||
      (pos == cover_sm::POSITION_CLOSED &&
       (raw_state_ == packet::state::BOTTOM || raw_state_ == packet::state::BOTTOM_TILT));
  const char *source = confirmed_ && endpoint && std::holds_alternative<cover_sm::Idle>(state_) ? "motor_confirmed"
                       : known                                                                  ? "time_estimated"
                                                                                                : "unknown";
  const char *rf = elero_state_to_string(raw_state_);
  if (current_operation != operation || published_state_ != rf || published_reason_ != reason_) {
    ESP_LOGD(TAG, "STATE t=%lu device=0x%06x reason=%s raw=%s position=%.3f known=%u source=%s response_age=%lu",
             static_cast<unsigned long>(now), static_cast<unsigned>(profile_.status_address), reason_, rf, pos, known,
             source, static_cast<unsigned long>(now - last_seen_ms_));
  }
  if (published_position_ != percent || current_operation != operation || published_source_ != source ||
      published_reason_ != reason_) {
    // The native API requires a finite height even before the first reference.
    position = known ? percent / 100.0f : 0.5f;
    tilt = 0.0f;
    current_operation = operation;
    publish_state();
  }
#ifdef USE_SENSOR
  if (rssi_sensor_ && published_rssi_ != rssi_)
    rssi_sensor_->publish_state(static_cast<float>(rssi_));
#endif
#ifdef USE_TEXT_SENSOR
  if (rf_state_sensor_ && published_state_ != rf)
    rf_state_sensor_->publish_state(rf);
  if (position_source_sensor_ && published_source_ != source)
    position_source_sensor_->publish_state(source);
  if (transition_reason_sensor_ && published_reason_ != reason_)
    transition_reason_sensor_->publish_state(reason_);
#endif
  published_position_ = percent;
  published_state_ = rf;
  published_reason_ = reason_;
  published_source_ = source;
  published_rssi_ = rssi_;
  last_published_ms_ = now;
}

}  // namespace esphome::elero
