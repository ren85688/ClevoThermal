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

    // Runs task on the dedicated worker and waits at most timeout. Returns false
    // on timeout/stop; once timed out, later calls fail immediately.
    bool run(std::function<void()> task);
    bool unresponsive() const;

private:
    std::shared_ptr<State> state_;
    std::chrono::milliseconds timeout_;
    std::string label_;
    std::mutex caller_mu_;
};

} // namespace cfc
