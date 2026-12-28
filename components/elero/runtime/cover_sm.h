/// @file cover_sm.h
/// @brief Cover state machine — variant-based FSM with derived position.
///
/// States carry exactly the data needed for that state.
/// Position is always DERIVED from (state, now, durations), never stored separately.
/// Invalid transitions don't compile — std::visit forces exhaustive handling.
///
/// States: Idle, Opening, Closing, Stopping
/// Stopping = post-stop cooldown (replaces the old idle_from_stop boolean)

#pragma once

#include <cstdint>
#include <variant>

namespace esphome::elero::cover_sm {

// ═══════════════════════════════════════════════════════════════════════════════
// POSITION CONSTANTS
// ═══════════════════════════════════════════════════════════════════════════════

constexpr float POSITION_CLOSED = 0.0f;   ///< Fully closed (bottom)
constexpr float POSITION_OPEN = 1.0f;     ///< Fully open (top)
constexpr float NO_TARGET = -1.0f;        ///< No intermediate target position

// ═══════════════════════════════════════════════════════════════════════════════
// STATES — each carries exactly its own data
// ═══════════════════════════════════════════════════════════════════════════════

/// ESPHome-compatible operation enum.
enum class Operation : uint8_t { IDLE = 0, OPENING = 1, CLOSING = 2 };

struct Idle {
    float position{0.5f};  ///< Internal estimate; validity lives in Context
    Operation completed{Operation::IDLE};
    bool estimated_endpoint{false};
};

struct Opening {
    float    start_position{POSITION_CLOSED};
    uint32_t start_ms{0};
    uint8_t local_counter{0};  ///< Zero for movement observed over RF.
};

struct Closing {
    float    start_position{POSITION_CLOSED};
    uint32_t start_ms{0};
    uint8_t local_counter{0};  ///< Zero for movement observed over RF.
};

/// Hold the estimated position until a report or the post-stop query.
struct Stopping {
    float    position{POSITION_CLOSED};  ///< Frozen at moment of stop
    uint32_t stop_ms{0};
};

using State = std::variant<Idle, Opening, Closing, Stopping>;

// One deadline in the existing cover tick. A reply ends the retry cycle.
class StatusChecks {
 public:
    static constexpr uint32_t PERIOD_MS = 120000;
    static constexpr uint32_t FIRST_RETRY_MS = 15000;
    static constexpr uint32_t SECOND_RETRY_MS = 30000;
    static constexpr uint32_t RECOVERY_MS = 60000;

    void schedule(uint32_t now, uint32_t delay = PERIOD_MS) {
        next_ms_ = now + delay;
        attempts_ = 0;
    }

    bool due(uint32_t now) const {
        return static_cast<int32_t>(now - next_ms_) >= 0;
    }

    void queued(uint32_t now, uint8_t counter) {
        counter_ = counter;
        queued_ms_ = now;
        superseded_ = false;
        // A valid reply resets attempts_ via schedule(). Otherwise stay at
        // the recovery interval after the third unanswered request.
        if (attempts_ < 3) ++attempts_;
        next_ms_ = now + (attempts_ == 1 ? FIRST_RETRY_MS : attempts_ == 2 ? SECOND_RETRY_MS : RECOVERY_MS);
    }

    void control(uint32_t now, uint32_t settle_ms) {
        // A late CHECK reply can otherwise undo a newer movement command.
        superseded_ = counter_ != 0 && now - queued_ms_ < 500;
        schedule(now, settle_ms);
    }

    bool stale(uint32_t now, uint8_t echoed_counter) const {
        return superseded_ && counter_ == echoed_counter && now - queued_ms_ < 500;
    }

 private:
    uint32_t next_ms_{}, queued_ms_{};
    uint8_t attempts_{}, counter_{};
    bool superseded_{false};
};

// ═══════════════════════════════════════════════════════════════════════════════
// CONTEXT — immutable device parameters, passed to transition functions
// ═══════════════════════════════════════════════════════════════════════════════

struct Context {
    uint32_t open_duration_ms{0};       ///< Time for full open (0 = no position tracking)
    uint32_t close_duration_ms{0};      ///< Time for full close (0 = no position tracking)
    uint32_t movement_timeout_ms{120000};     ///< Force idle after this long
    uint32_t post_stop_cooldown_ms{3000};     ///< Delay before post-stop query
    uint32_t endpoint_margin_ms{0};          ///< 0 disables calibrated endpoint fallback
    bool position_known{false};            ///< Unknown origin requires a full travel interval
};

// ═══════════════════════════════════════════════════════════════════════════════
// DERIVED VALUES — pure functions, no mutation
// ═══════════════════════════════════════════════════════════════════════════════

/// Current cover position (0.0 = closed, 1.0 = open).
/// Computed from state + elapsed time. Never stored.
float position(const State &state, uint32_t now, const Context &ctx);

/// Whether the cover supports position tracking (both durations non-zero).
bool has_position_tracking(const Context &ctx);

/// Whether the cover is currently in motion.
bool is_moving(const State &state);

/// Whether the cover is in a stable state (Idle or Stopping).
bool is_idle(const State &state);

/// Map current state to ESPHome operation enum.
Operation operation(const State &state);

// ═══════════════════════════════════════════════════════════════════════════════
// TRANSITIONS — pure functions returning new state
// ═══════════════════════════════════════════════════════════════════════════════

/// Process an RF status packet from the blind.
/// @param state Current state
/// @param state_byte The Elero state byte (packet::state::*)
/// @param now Current millis()
/// @param ctx Device parameters
/// @return New state (may be unchanged)
State on_rf_status(const State &state, uint8_t state_byte, uint32_t now, const Context &ctx,
                   uint8_t echoed_counter = 0);

/// Process a local or observed travel command.
/// @param state Current state
/// @param cmd_byte The Elero command byte (packet::command::*)
/// @param now Current millis()
/// @param ctx Device parameters
/// @return New state (may be unchanged)
State on_command(const State &state, uint8_t cmd_byte, uint32_t now, const Context &ctx,
                 uint8_t local_counter = 0);

/// Process a time tick — checks movement timeout and cooldown expiration.
/// Call this periodically from loop().
/// @return New state (may be unchanged)
State on_tick(const State &state, uint32_t now, const Context &ctx);

}  // namespace esphome::elero::cover_sm
