/// @file cover_sm.cpp
/// @brief Cover state machine transition implementations.

#include "cover_sm.h"
#include "../protocol/packet.h"
#include <algorithm>

namespace esphome::elero::cover_sm {

template<class... Ts> struct overloaded : Ts... { using Ts::operator()...; };
template<class... Ts> overloaded(Ts...) -> overloaded<Ts...>;

// ─── Position helpers ───────────────────────────────────────────────────────

static float position_during_opening(float start, uint32_t start_ms,
                                     uint32_t now, uint32_t dur) {
    if (dur == 0) return start;
    float elapsed = static_cast<float>(now - start_ms) / static_cast<float>(dur);
    return std::min(POSITION_OPEN, start + elapsed);
}

static float position_during_closing(float start, uint32_t start_ms,
                                     uint32_t now, uint32_t dur) {
    if (dur == 0) return start;
    float elapsed = static_cast<float>(now - start_ms) / static_cast<float>(dur);
    return std::max(POSITION_CLOSED, start - elapsed);
}

// ─── Derived values ─────────────────────────────────────────────────────────

float position(const State &state, uint32_t now, const Context &ctx) {
    return std::visit(overloaded{
        [](const Idle &s) -> float { return s.position; },
        [](const Stopping &s) -> float { return s.position; },
        [&](const Opening &s) -> float {
            return position_during_opening(s.start_position, s.start_ms,
                                           now, ctx.open_duration_ms);
        },
        [&](const Closing &s) -> float {
            return position_during_closing(s.start_position, s.start_ms,
                                           now, ctx.close_duration_ms);
        },
    }, state);
}

bool has_position_tracking(const Context &ctx) {
    return ctx.open_duration_ms > 0 && ctx.close_duration_ms > 0;
}

bool is_moving(const State &state) {
    return std::holds_alternative<Opening>(state) ||
           std::holds_alternative<Closing>(state);
}

bool is_idle(const State &state) {
    return std::holds_alternative<Idle>(state) ||
           std::holds_alternative<Stopping>(state);
}

Operation operation(const State &state) {
    return std::visit(overloaded{
        [](const Idle &) { return Operation::IDLE; },
        [](const Stopping &) { return Operation::IDLE; },
        [](const Opening &) { return Operation::OPENING; },
        [](const Closing &) { return Operation::CLOSING; },
    }, state);
}

// ─── Helpers for transitions ────────────────────────────────────────────────

/// Classify an RF state byte as indicating upward movement.
static bool is_rf_moving_up(uint8_t s) {
    return s == packet::state::MOVING_UP || s == packet::state::START_MOVING_UP;
}

/// Classify an RF state byte as indicating downward movement.
static bool is_rf_moving_down(uint8_t s) {
    return s == packet::state::MOVING_DOWN || s == packet::state::START_MOVING_DOWN;
}

/// Classify an RF state byte as indicating movement stopped (any reason).
static bool is_rf_stopped(uint8_t s) {
    return s == packet::state::STOPPED ||
           s == packet::state::INTERMEDIATE ||
           s == packet::state::BLOCKING ||
           s == packet::state::OVERHEATED ||
           s == packet::state::TIMEOUT;
}

// ─── RF Status transitions ─────────────────────────────────────────────────

State on_rf_status(const State &state, uint8_t state_byte, uint32_t now,
                   const Context &ctx, uint8_t echoed_counter) {
    const uint8_t s = state_byte;
    // The travel reply can describe the origin before the motor starts.
    // Only the matching command echo gets this exception, never a later CHECK.
    if (echoed_counter != 0) {
        const auto *up = std::get_if<Opening>(&state);
        const auto *down = std::get_if<Closing>(&state);
        if (up && up->local_counter == echoed_counter &&
            (s == packet::state::BOTTOM || s == packet::state::BOTTOM_TILT || s == packet::state::STOPPED))
            return state;
        if (down && down->local_counter == echoed_counter &&
            (s == packet::state::TOP || s == packet::state::TOP_TILT || s == packet::state::STOPPED))
            return state;
    }
    // Both height limits override estimates, even during the STOP cooldown.
    if (s == packet::state::TOP || s == packet::state::TOP_TILT) return Idle{POSITION_OPEN};
    if (s == packet::state::BOTTOM || s == packet::state::BOTTOM_TILT) return Idle{POSITION_CLOSED};

    return std::visit(overloaded{
        // ── From Idle ──────────────────────────────────────────────
        [&](const Idle &idle) -> State {
            if ((idle.completed == Operation::OPENING && s == packet::state::MOVING_UP) ||
                (idle.completed == Operation::CLOSING && s == packet::state::MOVING_DOWN)) return state;
            if (is_rf_moving_up(s)) return Opening{idle.position, now};
            if (is_rf_moving_down(s)) return Closing{idle.position, now};
            if (is_rf_stopped(s) || s == packet::state::TILT) return Idle{idle.position};
            return state;
        },

        // ── From Opening ───────────────────────────────────────────
        [&](const Opening &opening) -> State {
            if (s == packet::state::TILT) {
                float pos = position_during_opening(
                    opening.start_position, opening.start_ms,
                    now, ctx.open_duration_ms);
                return Stopping{pos, now};
            }
            if (is_rf_stopped(s)) {
                float pos = position_during_opening(
                    opening.start_position, opening.start_ms,
                    now, ctx.open_duration_ms);
                return Stopping{pos, now};
            }
            // Direction change from blind itself
            if (is_rf_moving_down(s)) {
                float pos = position_during_opening(
                    opening.start_position, opening.start_ms,
                    now, ctx.open_duration_ms);
                return Closing{pos, now};
            }
            // Still opening — no change
            return state;
        },

        // ── From Closing ───────────────────────────────────────────
        [&](const Closing &closing) -> State {
            if (s == packet::state::TILT) {
                float pos = position_during_closing(
                    closing.start_position, closing.start_ms,
                    now, ctx.close_duration_ms);
                return Stopping{pos, now};
            }
            if (is_rf_stopped(s)) {
                float pos = position_during_closing(
                    closing.start_position, closing.start_ms,
                    now, ctx.close_duration_ms);
                return Stopping{pos, now};
            }
            // Direction change from blind itself
            if (is_rf_moving_up(s)) {
                float pos = position_during_closing(
                    closing.start_position, closing.start_ms,
                    now, ctx.close_duration_ms);
                return Opening{pos, now};
            }
            // Still closing — no change
            return state;
        },

        // ── From Stopping (cooldown) ───────────────────────────────
        [&](const Stopping &stop) -> State {
            if (is_rf_moving_up(s)) return Opening{stop.position, now};
            if (is_rf_moving_down(s)) return Closing{stop.position, now};
            return state;
        },
    }, state);
}

// ─── User Command transitions ──────────────────────────────────────────────

State on_command(const State &state, uint8_t cmd_byte, uint32_t now,
                 const Context &ctx, uint8_t local_counter) {
    const float pos = position(state, now, ctx);
    if (cmd_byte == packet::command::STOP) {
        if (is_moving(state)) return Stopping{pos, now};
        return Idle{pos};
    }
    if (cmd_byte == packet::command::UP || cmd_byte == packet::command::TILT) {
        if (const auto *up = std::get_if<Opening>(&state))
            return Opening{up->start_position, up->start_ms, local_counter};
        return Opening{pos, now, local_counter};
    }
    if (cmd_byte == packet::command::DOWN) {
        if (const auto *down = std::get_if<Closing>(&state))
            return Closing{down->start_position, down->start_ms, local_counter};
        return Closing{pos, now, local_counter};
    }
    return state;
}

// ─── Tick transitions (timeouts) ────────────────────────────────────────────

State on_tick(const State &state, uint32_t now, const Context &ctx) {
    return std::visit(overloaded{
        [&](const Idle &) -> State { return state; },

        [&](const Opening &s) -> State {
            // Use the remaining distance from the movement origin; unknown height uses full travel.
            // This settles the estimate only; it never fabricates an RF endpoint.
            const bool fallback = ctx.endpoint_margin_ms > 0 && has_position_tracking(ctx);
            const float remaining = ctx.position_known ? 1.0f - s.start_position : 1.0f;
            if (fallback && (now - s.start_ms) >=
                ctx.open_duration_ms * remaining + ctx.endpoint_margin_ms)
                return Idle{POSITION_OPEN, s.local_counter ? Operation::OPENING : Operation::IDLE, true};
            if (!fallback && (now - s.start_ms) >= ctx.movement_timeout_ms) {
                float pos = position_during_opening(
                    s.start_position, s.start_ms, now, ctx.open_duration_ms);
                return Idle{pos};
            }
            return state;
        },

        [&](const Closing &s) -> State {
            // Use the remaining distance from the movement origin; unknown height uses full travel.
            // This settles the estimate only; it never fabricates an RF endpoint.
            const bool fallback = ctx.endpoint_margin_ms > 0 && has_position_tracking(ctx);
            const float remaining = ctx.position_known ? s.start_position : 1.0f;
            if (fallback && (now - s.start_ms) >=
                ctx.close_duration_ms * remaining + ctx.endpoint_margin_ms)
                return Idle{POSITION_CLOSED, s.local_counter ? Operation::CLOSING : Operation::IDLE, true};
            if (!fallback && (now - s.start_ms) >= ctx.movement_timeout_ms) {
                float pos = position_during_closing(
                    s.start_position, s.start_ms, now, ctx.close_duration_ms);
                return Idle{pos};
            }
            return state;
        },

        [&](const Stopping &s) -> State {
            if ((now - s.stop_ms) >= ctx.post_stop_cooldown_ms) {
                return Idle{s.position};
            }
            return state;
        },
    }, state);
}

}  // namespace esphome::elero::cover_sm
