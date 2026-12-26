#pragma once
#include "esphome/components/button/button.h"
#include "../cover/yaml_cover.h"

namespace esphome::elero {

class RefreshButton final : public button::Button {
 public:
  explicit RefreshButton(YamlCover *cover) : cover_(cover) {}

 protected:
  void press_action() override { cover_->query_status(); }

 private:
  YamlCover *cover_;
};

class TiltStepButton final : public button::Button {
 public:
  TiltStepButton(YamlCover *cover, bool up) : cover_(cover), up_(up) {}

 protected:
  void press_action() override { cover_->tilt_step(up_); }

 private:
  YamlCover *cover_;
  bool up_;
};
}  // namespace esphome::elero
