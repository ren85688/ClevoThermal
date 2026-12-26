// Detached single-worker executor for non-cancellable hardware/system calls.
#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

namespace cfc {

class TimedExecutor {
public:
    struct State;
    TimedExecutor(std::chrono::milliseconds timeout, std::string label);
    ~TimedExecutor();
    TimedExecutor(const TimedExecutor&) = delete;
    TimedExecutor& operator=(const TimedExecutor&) = delete;

    enum class RunResult { Ok, TaskException, Timeout, Stopped };
    enum class AsyncStart { Started, Busy, Unavailable };
    enum class AsyncPoll { Idle, Pending, Ok, TaskException, Timeout, Stopped };

    // Runs task on the dedicated worker and waits at most timeout. Ok means the
    // task returned normally; TaskException means it threw (worker stays
    // healthy, unresponsive stays false); Timeout/Stopped mean the task did not
    // finish in time and the executor is now permanently unresponsive.
    RunResult run_result(std::function<void()> task);
    // Convenience wrapper; true only for RunResult::Ok.
    bool run(std::function<void()> task);

    // Non-blocking call pair used by auxiliary polling: start_async submits at
    // most one request (Busy while a task is still running, Unavailable once
    // stopped/unresponsive); poll_async never waits and reports Pending until
    // the worker finishes, then enforces the timeout without blocking the
    // caller. A timed-out task keeps running in the detached worker while its
    // caller can continue; its private result buffer must stay shared-owned.
    AsyncStart start_async(std::function<void()> task);
    AsyncPoll poll_async();
    bool unresponsive() const;
    // Clears the unresponsive latch only if the previously timed-out task has
    // actually finished and the worker is idle again (a fresh session can then
    // be attempted). Returns true when the executor is usable.
    bool try_recover();

private:
    std::shared_ptr<State> state_;
    std::chrono::milliseconds timeout_;
    std::string label_;
    std::mutex caller_mu_;
    bool async_active_ = false;
    std::chrono::steady_clock::time_point async_deadline_{};
};

} // namespace cfc
