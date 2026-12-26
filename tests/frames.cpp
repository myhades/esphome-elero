#include "command_sender.h"
#include <cassert>
#include <cstring>

using namespace esphome::elero;
using namespace esphome::elero::packet;

namespace {
// Captured frames with example source and destination addresses.
constexpr uint8_t STOP[] = {
    0x1d, 0xe4, 0x69, 0x11, 0x1a, 1, 0x11, 1,2,3, 4,5,6, 1,2,3, 1, 7,8,9, 0,1,
    0xca,0xe1,0x75,0x26,0x4a,0x41,0xc6,0xe5, 0x10,0xff};
constexpr uint8_t STATUS[] = {
    0x1d, 0x73, 0xca, 0x10, 0, 1, 2, 4,5,6, 4,5,6, 1,2,3, 1, 1,2,3, 1,0x62,
    0xb5,0xdb,0xf1,0x30,0x96,0x87,0x34,0x6d, 0x10,0xff};
constexpr uint8_t CHECK[] = {
    0x1d, 2, 0x6a, 0, 0x0a, 1, 0x11, 1,2,3, 1,2,3, 1,2,3, 1, 4,5,6, 0,4,
    0x83,0xab,0x0f,0x50,0x79,0xa7,0xd3,0x6d};
constexpr uint8_t UP[] = {
    0x1b, 4, 0x44, 0x10, 0, 1, 0x11, 1,2,3, 1,2,3, 1,2,3, 1, 0x11, 0,3,
    0xda,0xc8,0xb7,0xe3,0xfa,0xc8,0x86,0x4f};
constexpr uint8_t GROUP[] = {
    0x1e, 0x80, 0x45, 0x11, 0x1a, 1, 0xff, 1,2,3, 4,5,6, 1,2,3, 4, 0x11,2,3,4, 0,3,
    0x4b,0xdb,0xd0,0x30,0xc7,0x87,0x4d,0x8d, 0x19,0xff};

struct Hub {
  EleroCommand last{};
  unsigned calls{};
  uint8_t frames{};
  bool request_tx(TxClient *, const EleroCommand &cmd, uint8_t count) {
    ++calls;
    frames = count;
    last = cmd;
    return true;
  }
};

void test_group_stop() {
  // One MonoTel 2 press. The second receiver responds and drops out of both retries.
  constexpr uint8_t direct[] = {
      0x20,1,0x6a,0x10,0,1,0x11, 1,2,3, 1,2,3, 1,2,3, 2, 7,8,9, 4,5,6, 0,1,
      0x81,0x6d,0x46,0xab,0x71,0x5d,0xd5,0x57, 0x42,0xb0};
  constexpr uint8_t reply[] = {
      0x1d,0xd4,0xca,0x10,0x0a,1,1, 4,5,6, 4,5,6, 1,2,3, 1, 1,2,3, 1,0x62,
      0xf2,0x66,0xbc,0xaa,0xde,0x55,0x73,0x91, 0x14,0xb0};
  constexpr uint8_t retry[] = {
      0x1d,2,0x6a,0x10,0x0a,1,0x11, 1,2,3, 1,2,3, 1,2,3, 1, 7,8,9, 0,1,
      0x81,0x6d,0x46,0xab,0x71,0x5d,0xd5,0x57, 0x4c,0xb1};
  constexpr uint8_t relay[] = {
      0x1d,3,0x69,0x11,0x1a,1,0x11, 1,2,3, 10,11,12, 1,2,3, 1, 7,8,9, 0,1,
      0x81,0x6d,0x46,0xab,0x71,0x5d,0xd5,0x57, 0xf2,0xaf};
  auto targets = [](const auto &raw, uint32_t address) {
    const auto frame = parse_packet(raw, sizeof raw);
    assert(frame.valid);
    if (is_command_packet(frame.type)) assert(frame.command == command::STOP);
    return command_targets(frame.type, raw, frame.dests_len, address);
  };
  const auto status = parse_packet(reply, sizeof reply);
  assert(status.valid && status.state == state::STOPPED && status.src_addr == 0x040506);
  assert(targets(direct, 0x070809) && targets(direct, status.src_addr));
  assert(!targets(direct, 0x090405) && !targets(direct, 0x010203));
  assert(!targets(reply, 0x010203) && !targets(GROUP, 0x110203));
  assert(targets(retry, 0x070809) && !targets(retry, status.src_addr));
  assert(targets(relay, 0x070809) && !targets(relay, status.src_addr));
}

void test_interruptions() {
  MockTimeProvider clock;
  set_time_provider(&clock);
  for (uint32_t start : {1000u, 0x80000010u, 0xfffffffcu}) {
    button::Burst burst{3, start, 0};
    assert(!burst.wait_ms(start));
    burst.finish_frame(true, start + 5);
    assert(burst.remaining == 2 && burst.wait_ms(start + 5) == 33);
    assert(burst.wait_ms(start + 37) == 1 && burst.wait_ms(start + 38) == 0);
    // A long in-flight reception or late wake must never compress the next gap.
    burst.started_ms = start + 45;
    burst.finish_frame(true, start + 80);
    assert(burst.remaining == 1 && burst.wait_ms(start + 80) == 10);
    burst.finish_frame(true, start + 95);
    assert(!burst.remaining);

    for (int completed = -1; completed <= 3; ++completed) {
      clock.current_time = start;
      CommandSender sender;
      Hub hub;
      sender.command().counter = 255;
      assert(sender.enqueue(0x21));
      const auto prior = sender.generation();
      if (completed >= 0) {
        sender.process_queue(clock.millis(), &hub, "test");
        assert(hub.calls == 1 && hub.frames == 3 && hub.last.counter == 255);
      }
      for (int i = 0; i < completed; ++i) {
        sender.complete_if_current(prior, true);
        clock.advance(38);
        sender.process_queue(clock.millis(), &hub, "test");
        assert(hub.calls == 1);
      }
      sender.clear_queue();
      sender.clear_queue();
      assert(sender.enqueue(command::STOP));
      sender.process_queue(clock.millis(), &hub, "test");
      assert(hub.last.payload[4] == command::STOP && hub.last.counter == (completed >= 0 ? 1 : 255));
      if (completed >= 0 && completed < 3) {
        assert(sender.generation() != prior);
        sender.complete_if_current(prior, true);
        sender.complete_if_current(prior, false);
        assert(sender.state() == CommandSender::State::TX_PENDING);
      }
      for (int i = 0; i < 3; ++i) {
        assert(sender.is_busy());
        sender.complete_if_current(sender.generation(), true);
      }
      assert(!sender.is_busy());
    }
  }
  for (bool timeout : {true, false}) {
    CommandSender sender;
    Hub hub;
    assert(!sender.enqueue(0x41, 0) && !sender.enqueue(0x41, 4));
    assert(sender.enqueue(0x41));
    sender.process_queue(clock.millis(), &hub, "test");
    sender.on_tx_complete(true);
    if (timeout) {
      const auto old = sender.generation();
      clock.advance(CommandSender::TX_PENDING_TIMEOUT_MS + 1);
      sender.process_queue(clock.millis(), &hub, "test");
      assert(sender.generation() != old);
    } else {
      sender.on_tx_complete(false);
    }
    clock.advance(50);
    sender.process_queue(clock.millis(), &hub, "test");
    assert(hub.calls == 2 && hub.frames == 2 && hub.last.counter == 1);
  }
  button::Burst failed{3, 0, 0};
  failed.finish_frame(false, 5);
  assert(!failed.remaining);
  set_time_provider(nullptr);
}
}  // namespace

void test_frames() {
  test_group_stop();
  test_interruptions();
  auto stop = parse_packet(STOP, sizeof STOP);
  assert(stop.valid && stop.command == command::STOP && stop.counter == 228 && stop.prefix[1] == 1);
  assert(stop.dst_addr == 0x070809 && stop.bwd_addr == 0x040506 && stop.src_addr == 0x010203);
  uint8_t copy[sizeof STOP];
  memcpy(copy, STOP, sizeof STOP);
  copy[pkt_offset::BWD_ADDR] = 9;
  auto relayed = parse_packet(copy, sizeof copy);
  assert(relayed.valid && relayed.bwd_addr != stop.bwd_addr);
  RecentCommand recent;
  const uint32_t t = 0xffffff80;
  assert(!recent.repeated(t, stop.type, stop.counter, stop.command));
  assert(recent.repeated(t + 234, relayed.type, relayed.counter, relayed.command));
  assert(!recent.repeated(t + 500, stop.type, stop.counter, stop.command));
  assert(!recent.repeated(t + 501, stop.type, stop.counter + 1, stop.command));
  assert(!recent.repeated(t + 502, stop.type, stop.counter + 1, 0x21));
  auto status = parse_packet(STATUS, sizeof STATUS);
  assert(status.valid && status.state == state::BOTTOM && status.channel == 2 && status.counter == 115);
  auto group = parse_packet(GROUP, sizeof GROUP);
  assert(group.valid && group.dests_len == 4 && group.prefix[1] == 3 && group.dst_addr == 17);
  static_assert(sizeof(stop.payload) == 8);
  uint8_t buf[FIFO_LENGTH]{};
  assert(build_tx_packet({2, 0x040506, 0x010203, 17}, buf) == sizeof CHECK);
  assert(!memcmp(buf, CHECK, sizeof CHECK));
  assert(build_button_packet({4, 0x010203, 17, 0x21}, buf) == sizeof UP);
  assert(!memcmp(buf, UP, sizeof UP));
  for (uint8_t cmd : {0x21, 0x41, 0x10}) {
    auto n = build_button_packet({4, 0x010203, 17, cmd}, buf);
    buf[n + 1] = 0x80;
    auto r = parse_packet(buf, n + 2);
    assert(r.valid && r.command == cmd && r.prefix[1] == 3 && r.dst_addr == 17);
  }
  for (size_t n = 0; n < sizeof STATUS; ++n) assert(!parse_packet(STATUS, n).valid);
  memcpy(buf, STATUS, sizeof STATUS);
  buf[31] &= 0x7f;
  auto bad = parse_packet(buf, sizeof STATUS);
  assert(!bad.valid && bad.reject_reason == ParseResult::BAD_CRC && !bad.state);
  buf[31] = 0xff;
  buf[16] = 255;
  assert(!parse_packet(buf, sizeof STATUS).valid);
  buf[16] = 1;
  buf[2] = 0x71;
  assert(!parse_packet(buf, sizeof STATUS).valid);
  GroupButtonTxParams params;
  params.dest_channels = GROUP;
  params.num_dests = 255;
  assert(!build_group_button_packet(params, buf));
}
