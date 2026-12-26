// Pure decisions for the pause button and the automatic re-takeover timer.
// Kept separate from ui.cpp so the state rules are unit-testable without a
// window or the Win32 message loop.
#pragma once

namespace cfc::ui_retry {

struct State {
    bool error = false;            // terminal error shown (reload required)
    bool engine_busy = false;      // a Start/Stop command is queued or running
    bool starting = false;         // start command in flight
    bool stopping = false;         // stop command in flight
    bool paused = false;           // user paused (or cancelled a pending retry)
    bool auto_retry_waiting = false; // backoff timer armed for automatic retakeover
    bool reload_after_op = false;  // a reload waits for the in-flight op
    bool shutting_down = false;    // exit in progress
};

enum class PauseAction {
    None,                  // button disabled / no-op
    Start,                 // resume (also supersedes a pending auto retry)
    Stop,                  // hand fans back to EC auto and pause
    CancelRetryAndPause,   // waiting period: cancel the timer and stay paused
};

struct PauseButton {
    bool enabled = false;
    const wchar_t* label = L"";
};

// During an auto-retry wait (no engine operation in flight) pause stays
// enabled and its label is the action it performs ("暂停调速": cancel retry).
// Only a terminal error, an in-flight engine command or shutdown disable it.
inline PauseButton pause_button(const State& s) {
    PauseButton b;
    b.enabled = !s.error && !s.engine_busy && !s.shutting_down;
    if (s.starting)
        b.label = L"启动中…";
    else if (s.stopping)
        b.label = L"正在暂停…";
    else if (s.paused)
        b.label = L"开始调速";
    else
        b.label = L"暂停调速";
    return b;
}

inline PauseAction decide_pause(const State& s) {
    if (s.shutting_down || s.error || s.engine_busy)
        return PauseAction::None;
    if (s.auto_retry_waiting) {
        // A paused state with a timer still armed is not produced by the UI,
        // but if seen, resuming supersedes the retry instead of leaving a
        // second start path behind.
        return s.paused ? PauseAction::Start : PauseAction::CancelRetryAndPause;
    }
    return s.paused ? PauseAction::Start : PauseAction::Stop;
}

enum class RetryTimerDecision {
    Ignore,       // not waiting, paused, reloading, shutting down or terminal error
    Reschedule,   // another engine operation is in flight; check again in 1 s
    StartAttempt, // launch the next automatic re-takeover attempt
};

inline RetryTimerDecision decide_retry_timer(const State& s) {
    if (!s.auto_retry_waiting)
        return RetryTimerDecision::Ignore;
    if (s.shutting_down || s.paused || s.error || s.reload_after_op)
        return RetryTimerDecision::Ignore;
    if (s.engine_busy || s.starting || s.stopping)
        return RetryTimerDecision::Reschedule;
    return RetryTimerDecision::StartAttempt;
}

// A failed Start that belongs to a superseded context (user paused, reload or
// exit in progress) must not schedule another retry or raise a terminal error.
inline bool start_failure_is_superseded(const State& s) {
    return s.shutting_down || s.reload_after_op || s.paused;
}

} // namespace cfc::ui_retry