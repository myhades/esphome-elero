#include "runtime/command_sender.h"
#include "protocol/profile.h"
#include "runtime/cover_sm.h"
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
  packet::TxParams last{};
  unsigned calls{};
  uint8_t frames{};
  bool request_tx(CommandSender *, const packet::TxParams &cmd, uint8_t count) {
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

  RfProfile profile{};
  profile.remote_address = 0x010203;
  profile.status_address = status.src_addr;
  profile.command_address = 0x070809;
  profile.channel = 17;
  profile.stop = {0x10, 0x44, 0x10, 0};
  auto observe = [&](const auto &raw) {
    const auto parsed = parse_packet(raw, sizeof raw);
    assert(parsed.valid);
    RfPacketInfo rx{};
    rx.src = parsed.src_addr;
    rx.type = parsed.type;
    rx.channel = parsed.channel;
    rx.command = parsed.command;
    rx.dests_len = parsed.dests_len;
    memcpy(rx.raw, raw, sizeof raw);
    return profile.observed_command(rx);
  };
  assert(observe(direct) == command::STOP);
  assert(observe(retry) == command::INVALID && observe(relay) == command::INVALID);
  assert(observe(reply) == command::INVALID);
  ++profile.channel;
  assert(observe(direct) == command::INVALID);
  --profile.channel;
  ++profile.remote_address;
  assert(observe(direct) == command::INVALID);
}

// Paired MonoTel 2. Source and motor addresses replaced with test addresses.
// Each direction starts on the channel. The sustained command and STOP are unicast.
void test_paired_remote() {
  RfProfile profile{};
  profile.remote_address = 0x010203;
  profile.status_address = 0x040506;
  profile.command_address = profile.status_address;
  profile.channel = 0x21;
  profile.up = {0x21, 0x6a, 0x10, 0, 0, 1, false, 1};
  profile.down = {0x41, 0x6a, 0x10, 0, 0, 1, false, 1};
  profile.stop = {0x10, 0x6a, 0x10, 0, 0, 1, false, 1};
  profile.check = {0, 0x6a, 0, 10, 0, 4, true, 1};
  auto verify = [&](const RfAction &action, const auto &capture, uint8_t observed) {
    auto params = profile.encode(action);
    params.counter = capture[1];
    uint8_t wire[CC1101_FIFO_LENGTH]{};
    auto n = build_tx_packet(params, wire);
    const auto parsed = parse_packet(capture, sizeof capture);
    assert(parsed.valid && parsed.command == action.command && parsed.prefix[1] == 1);
    // The remote's encoded block differs at the same header counter. Check
    // the entire routing header and prefix, then compare the parsed action.
    assert(n + CC1101_APPEND_SIZE == sizeof capture);
    assert(!memcmp(wire, capture, n - sizeof parsed.payload));
    wire[n + 1] = 0x80;
    const auto sent = parse_packet(wire, n + CC1101_APPEND_SIZE);
    assert(sent.valid && sent.command == parsed.command);
    RfPacketInfo rx{};
    rx.src = parsed.src_addr;
    rx.channel = parsed.channel;
    rx.type = parsed.type;
    rx.command = parsed.command;
    rx.dests_len = parsed.dests_len;
    memcpy(rx.raw, capture, sizeof capture);
    assert(profile.observed_command(rx) == observed);
    if (observed != command::INVALID) {
      Hub hub;
      CommandSender sender(params.counter);
      assert(sender.enqueue_encoded(params, action.packets));
      sender.process_queue(esphome::now_ms, &hub, "paired");
      assert(hub.calls == 1 && hub.frames == 1 && hub.last.dst_addr == profile.status_address);
      sender.on_tx_complete(true);
      assert(!sender.is_busy());
      rx.channel = 0x11;
      assert(profile.observed_command(rx) == command::INVALID);
    }
  };
  // Releasing a short press carries command zero but is not a status request.
  constexpr uint8_t release[] = {
      0x1b,36,0x44,0x10,0,1,0x21, 1,2,3, 1,2,3, 1,2,3, 1,0x21,0,1,
      0x6a,0x4b,0xa5,0xc0,0x5a,0xe7,0x16,0x2d,0x49,0xb0};
  constexpr uint8_t press_up[] = {
      0x1b,39,0x44,0x10,0,1,0x21, 1,2,3, 1,2,3, 1,2,3, 1,0x21,0,1,
      0x0c,0xd2,0x72,0x34,0x34,0x82,0x9c,0x8e,0x50,0xb1};
  constexpr uint8_t up[] = {
      0x1d,40,0x6a,0x10,0,1,0x21, 1,2,3, 1,2,3, 1,2,3, 1,4,5,6,0,1,
      0x19,0xcd,0xc2,0xeb,0x13,0xcd,0x59,0xe7,0x52,0xaf};
  constexpr uint8_t stop[] = {
      0x1d,41,0x6a,0x10,0,1,0x21, 1,2,3, 1,2,3, 1,2,3, 1,4,5,6,0,1,
      0x39,0x81,0x28,0x06,0x03,0x71,0xb9,0x75,0x54,0xb0};
  constexpr uint8_t press_down[] = {
      0x1b,42,0x44,0x10,0,1,0x21, 1,2,3, 1,2,3, 1,2,3, 1,0x21,0,1,
      0xe5,0x5f,0xc1,0x18,0x26,0x63,0xea,0x59,0x52,0xb0};
  constexpr uint8_t down[] = {
      0x1d,43,0x6a,0x10,0,1,0x21, 1,2,3, 1,2,3, 1,2,3, 1,4,5,6,0,1,
      0xb5,0xbe,0x8d,0x92,0x96,0xf4,0x3a,0x9c,0x50,0xaf};
  verify({0,0x44,0x10,0,0,1}, release, command::INVALID);
  const auto query = profile.encode(profile.check);
  assert(query.type == msg_type::COMMAND && query.command == command::CHECK && query.channel == 0x21);
  assert(query.dst_addr == profile.status_address && query.type2 == 0 && query.hop == 10 && query.payload_2 == 4);
  verify({0x20,0x44,0x10,0,0,1}, press_up, command::INVALID);
  verify(profile.up, up, command::UP);
  verify(profile.stop, stop, command::STOP);
  verify({0x40,0x44,0x10,0,0,1}, press_down, command::INVALID);
  verify(profile.down, down, command::DOWN);
  constexpr uint8_t stopped[] = {
      0x1d,4,0xca,0x10,0x0a,1,0x29, 4,5,6, 4,5,6, 1,2,3, 1,1,2,3,1,0x62,
      0xc3,0xd6,0x2f,0x3a,0x49,0x85,0xc2,0x61,0x07,0xaf};
  const auto reply = parse_packet(stopped, sizeof stopped);
  assert(reply.valid && reply.src_addr == profile.status_address && reply.dst_addr == profile.remote_address);
  assert(reply.state == state::STOPPED && reply.rssi == -70.5f);
}

void test_travel() {
  using namespace cover_sm;
  Context timing{};
  timing.open_duration_ms = 55000;
  timing.close_duration_ms = 52000;
  timing.endpoint_margin_ms = 2000;
  constexpr uint32_t start = 0xffffffe0u;
  auto travel = on_command(Idle{}, command::UP, start, timing);
  assert(is_moving(on_tick(travel, start + 56999, timing)));
  auto endpoint = on_tick(travel, start + 57000, timing);
  assert(std::get<Idle>(endpoint).estimated_endpoint);
  assert(position(endpoint, start + 57000, timing) == POSITION_OPEN);
  timing.position_known = true;
  auto down = on_command(endpoint, command::DOWN, start, timing);
  auto stopped = on_command(down, command::STOP, start + 13000, timing);
  assert(std::holds_alternative<Stopping>(stopped));
  assert(position(stopped, start + 13500, timing) == 0.75f);
  assert(is_moving(on_rf_status(stopped, state::MOVING_DOWN, start + 14000, timing)));
  for (auto limit : {state::TOP, state::TOP_TILT, state::BOTTOM, state::BOTTOM_TILT}) {
    auto at_limit = on_rf_status(stopped, limit, start + 13075, timing);
    assert(!std::get<Idle>(at_limit).estimated_endpoint);
    const bool top = limit == state::TOP || limit == state::TOP_TILT;
    assert(position(at_limit, start + 13075, timing) == (top ? POSITION_OPEN : POSITION_CLOSED));
  }
  auto confirmed = on_rf_status(down, state::BOTTOM, start + 15000, timing);
  assert(!std::get<Idle>(confirmed).estimated_endpoint);
  assert(position(confirmed, start + 15000, timing) == POSITION_CLOSED);

  // Captured UP from bottom, DOWN from top, and DOWN after a manual stop.
  timing.endpoint_margin_ms = 5000;
  auto up = on_command(Idle{0}, command::UP, start, timing, 159);
  up = on_rf_status(up, state::BOTTOM, start + 147, timing, 159);
  assert(operation(up) == Operation::OPENING);
  assert(is_idle(on_rf_status(up, state::BOTTOM, start + 3000, timing, 160)));
  up = on_tick(up, start + 60000, timing);
  assert(is_idle(on_rf_status(up, state::MOVING_UP, start + 120000, timing, 160)));
  assert(operation(on_rf_status(up, state::MOVING_DOWN, start + 120000, timing)) == Operation::CLOSING);

  down = on_command(up, command::DOWN, start, timing, 213);
  down = on_rf_status(down, state::TOP, start + 88, timing, 213);
  assert(operation(down) == Operation::CLOSING);
  for (int i = 1; i <= 3; ++i)
    down = on_rf_status(down, state::MOVING_DOWN, start + i * 5000, timing, 213 + i);
  stopped = on_command(down, command::STOP, start + 20000, timing);
  assert(position(stopped, start + 20000, timing) == 1.0f - 20000.0f / 52000.0f);
  stopped = on_tick(stopped, start + 23000, timing);
  assert(is_moving(on_rf_status(stopped, state::MOVING_DOWN, start + 24000, timing)));
  down = on_command(stopped, command::DOWN, start + 25000, timing, 225);
  down = on_rf_status(down, state::STOPPED, start + 25118, timing, 225);
  assert(operation(down) == Operation::CLOSING);
  assert(is_idle(on_rf_status(down, state::STOPPED, start + 28000, timing, 226)));
  assert(is_moving(on_tick(down, start + 61999, timing)));
  down = on_tick(down, start + 62001, timing);
  for (int i = 0; i < 30; ++i) {
    down = on_rf_status(down, state::MOVING_DOWN, start + 63000 + i * 5000, timing);
    assert(is_idle(down));
  }
  assert(is_moving(on_rf_status(down, state::START_MOVING_DOWN, start + 220000, timing)));
  auto limit = on_rf_status(down, state::BOTTOM, start + 220000, timing);
  assert(is_moving(on_rf_status(limit, state::MOVING_DOWN, start + 221000, timing)));
  auto remote = on_command(Idle{1}, command::DOWN, start, timing);
  auto expired = on_tick(remote, start + 57000, timing);
  assert(is_moving(on_rf_status(expired, state::MOVING_DOWN, start + 59000, timing)));
}

void test_status_checks() {
  using namespace cover_sm;
  for (uint32_t start : {1000u, 0xfffffff0u}) {
    StatusChecks checks;
    checks.schedule(start, 3000);
    uint32_t now = start + 3000;
    assert(!checks.due(now - 1) && checks.due(now));
    uint8_t sequence = 0;
    for (uint32_t interval : {15000u, 30000u, 60000u, 60000u, 60000u}) {
      assert(checks.due(now));
      checks.queued(now, ++sequence);
      now += interval;
      assert(!checks.due(now - 1));
    }
    assert(checks.due(now));
    checks.queued(now, ++sequence);
    checks.schedule(now + 100);
    assert(!checks.due(now + 120099));
    assert(checks.due(now + 120100));
    now += 120100;
    checks.queued(now, ++sequence);
    assert(!checks.due(now + 14999) && checks.due(now + 15000));
    now += 15000;
    checks.queued(now, ++sequence);
    now += 30000;
    // A long outage must not wrap the attempt count back to fast retries.
    for (unsigned i = 0; i < 300; ++i) {
      checks.queued(now, sequence = next_counter(sequence));
      assert(!checks.due(now + 59999) && checks.due(now + 60000));
      now += 60000;
    }

    checks.queued(start, 5);
    checks.control(start + 10, 3000);
    assert(checks.stale(start + 80, 5) && !checks.stale(start + 80, 6));
    assert(!checks.stale(start + 501, 5));
    assert(!checks.due(start + 3009) && checks.due(start + 3010));

    CommandSender sender;
    Hub hub;
    TxParams query{}, up{};
    query.command = command::CHECK;
    up.command = 0x21;
    assert(sender.enqueue_encoded(query, 1));
    sender.process_queue(start, &hub, "check");
    const auto old = sender.generation();
    sender.cancel_check();
    assert(!sender.is_busy() && old != sender.generation());
    assert(sender.enqueue_encoded(up, 1));
    sender.cancel_check();
    sender.process_queue(start, &hub, "up");
    sender.complete_if_current(old, true);
    assert(hub.last.command == 0x21 && sender.is_busy());
    assert(sender.queued_counter() == hub.last.counter);
    assert(sender.enqueue_encoded(up, 1));
    assert(sender.queued_counter() == next_counter(hub.last.counter));
  }
}

void test_interruptions() {
  auto &now = esphome::now_ms;
  packet::TxParams up{}, stop{}, down{};
  up.command = 0x21;
  down.command = 0x41;
  stop.command = command::STOP;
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
      now = start;
      CommandSender sender(255);
      Hub hub;
      assert(sender.enqueue_encoded(up, 3));
      const auto prior = sender.generation();
      if (completed >= 0) {
        sender.process_queue(now, &hub, "test");
        assert(hub.calls == 1 && hub.frames == 3 && hub.last.counter == 255);
      }
      for (int i = 0; i < completed; ++i) {
        sender.complete_if_current(prior, true);
        now += 38;
        sender.process_queue(now, &hub, "test");
        assert(hub.calls == 1);
      }
      sender.clear_queue();
      sender.clear_queue();
      assert(sender.enqueue_encoded(stop, 3));
      sender.process_queue(now, &hub, "test");
      assert(hub.last.command == command::STOP && hub.last.counter == (completed >= 0 ? 1 : 255));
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
    assert(!sender.enqueue_encoded(down, 0) && !sender.enqueue_encoded(down, 4));
    assert(sender.enqueue_encoded(down, 3));
    sender.process_queue(now, &hub, "test");
    sender.on_tx_complete(true);
    if (timeout) {
      const auto old = sender.generation();
      now += CommandSender::TX_PENDING_TIMEOUT_MS + 1;
      sender.process_queue(now, &hub, "test");
      assert(sender.generation() != old);
    } else {
      sender.on_tx_complete(false);
    }
    now += 50;
    sender.process_queue(now, &hub, "test");
    assert(hub.calls == 2 && hub.frames == 2 && hub.last.counter == 1);
  }
  button::Burst failed{3, 0, 0};
  failed.finish_frame(false, 5);
  assert(!failed.remaining);
}
}  // namespace

void test_frames() {
  static_assert(CC1101RxStatus::decode(0x00, 0x80).rssi == -74.0f);
  static_assert(CC1101RxStatus::decode(0x7f, 0x80).rssi == -10.5f);
  static_assert(CC1101RxStatus::decode(0x80, 0x80).rssi == -138.0f);
  static_assert(CC1101RxStatus::decode(0xff, 0x80).rssi == -74.5f);
  test_group_stop();
  test_paired_remote();
  test_travel();
  test_status_checks();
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
  assert(status.crc_ok && status.rssi == -66.0f && status.lqi == 127);
  assert(status.valid && status.state == state::BOTTOM && status.channel == 2 && status.counter == 115);
  auto group = parse_packet(GROUP, sizeof GROUP);
  assert(group.valid && group.dests_len == 4 && group.prefix[1] == 3 && group.dst_addr == 17);
  static_assert(sizeof(stop.payload) == 8);
  uint8_t buf[CC1101_FIFO_LENGTH]{};
  RfProfile profile{};
  profile.status_address = 0x040506;
  profile.command_address = 0x070809;
  profile.remote_address = 0x010203;
  profile.channel = 17;
  profile.up = {0x21, 0x44, 0x10, 0, 0, 3};
  profile.stop = {0x10, 0x44, 0x10, 0};
  profile.check = {0, 0x6a, 0, 10, 0, 4, true};
  auto check = profile.encode(profile.check);
  check.counter = 2;
  assert(build_tx_packet(check, buf) == sizeof CHECK);
  assert(!memcmp(buf, CHECK, sizeof CHECK));
  auto button_frame = profile.encode(profile.up);
  assert(button_frame.dst_addr == profile.command_address);
  button_frame.counter = 4;
  assert(build_tx_packet(button_frame, buf) == sizeof UP);
  assert(!memcmp(buf, UP, sizeof UP));
  for (uint8_t cmd : {0x21, 0x41, 0x10}) {
    button_frame.command = cmd;
    auto n = build_tx_packet(button_frame, buf);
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
}
