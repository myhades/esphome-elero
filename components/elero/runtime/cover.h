#pragma once

#include "hub.h"
#include "cover_sm.h"
#include "esphome/components/cover/cover.h"
#ifdef USE_SENSOR
#include "esphome/components/sensor/sensor.h"
#endif
#ifdef USE_TEXT_SENSOR
#include "esphome/components/text_sensor/text_sensor.h"
#endif

namespace esphome::elero {

// One statically configured entity owns its sender and travel estimate.
// Called on the ESPHome main loop after the hub drains TX completions and RX.
class YamlCover final : public cover::Cover, public Component {
 public:
  explicit YamlCover(Elero *hub) : hub_(hub) {}
  void set_profile(const RfProfile &profile) { profile_ = profile; }
  void set_travel_times(uint32_t open, uint32_t close, uint32_t margin) {
    timing_.open_duration_ms = open;
    timing_.close_duration_ms = close;
    timing_.endpoint_margin_ms = margin;
  }
  float get_setup_priority() const override { return setup_priority::DATA - 1.0f; }
  void setup() override;
  cover::CoverTraits get_traits() override;
  void tick(uint32_t now);
  void on_packet(const RfPacketInfo &frame);
  void cancel_pending();
  void query_status();
  void tilt_step(bool up);
  bool debug_send(int command, int type, int type2, int hop, int destination, int payload_1, int payload_2,
                  int packets);

#ifdef USE_SENSOR
  void set_rssi_sensor(sensor::Sensor *s) { rssi_sensor_ = s; }
#endif
#ifdef USE_TEXT_SENSOR
  void set_rf_state_sensor(text_sensor::TextSensor *s) { rf_state_sensor_ = s; }
  void set_position_source_sensor(text_sensor::TextSensor *s) { position_source_sensor_ = s; }
  void set_transition_reason_sensor(text_sensor::TextSensor *s) { transition_reason_sensor_ = s; }
#endif

 private:
  void control(const cover::CoverCall &call) override;
  void travel_(uint8_t command, float target = cover_sm::NO_TARGET);
  void publish_(uint32_t now);

  Elero *hub_;
  RfProfile profile_{};
  CommandSender sender_;
  packet::RecentCommand recent_;
  cover_sm::StatusChecks checks_;
  cover_sm::Context timing_{};
  cover_sm::State state_{cover_sm::Idle{}};
  cover_sm::Operation last_direction_{cover_sm::Operation::OPENING};
  float target_{cover_sm::NO_TARGET};
  bool tilting_{false};
  bool confirmed_{false};
  const char *reason_{"boot"};
  uint32_t last_seen_ms_{0};
  uint8_t raw_state_{0};
  int rssi_{0};

  uint32_t last_published_ms_{0};
  int published_position_{-2};
  int published_rssi_{-999};
  const char *published_state_{nullptr};
  const char *published_source_{nullptr};
  const char *published_reason_{nullptr};

#ifdef USE_SENSOR
  sensor::Sensor *rssi_sensor_{nullptr};
#endif
#ifdef USE_TEXT_SENSOR
  text_sensor::TextSensor *rf_state_sensor_{nullptr};
  text_sensor::TextSensor *position_source_sensor_{nullptr};
  text_sensor::TextSensor *transition_reason_sensor_{nullptr};
#endif
};

}  // namespace esphome::elero
