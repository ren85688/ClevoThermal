#include "timed_executor.hpp"

#include "log.hpp"

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <utility>

namespace cfc {

struct TimedExecutor::State {
    std::mutex mu;
    std::condition_variable cv;
    bool stop = false;
    bool request = false;
    bool reply = false;
    bool worker_exited = false;
    std::function<void()> task;
    std::atomic<bool> unresponsive{false};
};

namespace {

void executor_worker(const std::shared_ptr<TimedExecutor::State>& state) {
    struct ExitGuard {
        std::shared_ptr<TimedExecutor::State> state;
        ~ExitGuard() {
            {
                std::lock_guard lock(state->mu);
                state->request = false;
                state->task = {};
                state->worker_exited = true;
            }
            state->cv.notify_all();
        }
    } guard{state};
    for (;;) {
        std::function<void()> task;
        {
            std::unique_lock lock(state->mu);
            state->cv.wait(lock, [&] { return state->stop || state->request; });
            if (state->stop)
                return;
            task = std::move(state->task);
            state->request = false;
        }
        try {
            task();
        } catch (...) {
            errorf("timed executor task threw an exception");
        }
        task = {};
        {
            std::lock_guard lock(state->mu);
            state->reply = true;
        }
        state->cv.notify_all();
    }
}

} // namespace

TimedExecutor::TimedExecutor(std::chrono::milliseconds timeout, std::string label)
    : state_(std::make_shared<State>()), timeout_(timeout), label_(std::move(label)) {
    std::thread([state = state_] { executor_worker(state); }).detach();
}

TimedExecutor::~TimedExecutor() {
    {
        std::lock_guard lock(state_->mu);
        state_->stop = true;
    }
    state_->cv.notify_all();
    if (state_->unresponsive.load(std::memory_order_acquire))
        return;
    std::unique_lock lock(state_->mu);
    state_->cv.wait_for(lock, timeout_ + std::chrono::milliseconds(250),
                        [&] { return state_->worker_exited; });
}

bool TimedExecutor::run(std::function<void()> task) {
    std::lock_guard call_lock(caller_mu_);
    if (state_->unresponsive.load(std::memory_order_acquire))
        return false;
    std::unique_lock lock(state_->mu);
    if (state_->stop || !task)
        return false;
    state_->task = std::move(task);
    state_->request = true;
    state_->reply = false;
    state_->cv.notify_all();
    const bool answered = state_->cv.wait_for(lock, timeout_, [&] {
        return state_->reply || state_->stop;
    });
    if (!answered) {
        if (!state_->unresponsive.exchange(true, std::memory_order_acq_rel))
            errorf("{} timed out after {} ms; the native call is detached and hardware state "
                   "may be uncertain, refusing further calls",
                   label_, timeout_.count());
        return false;
    }
    return state_->reply;
}

bool TimedExecutor::unresponsive() const {
    return state_->unresponsive.load(std::memory_order_acquire);
}

} // namespace cfc
