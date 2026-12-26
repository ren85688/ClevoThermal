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
    bool task_threw = false;
    bool in_task = false;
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
            state->in_task = true;
        }
        bool threw = false;
        try {
            task();
        } catch (...) {
            threw = true;
            errorf("timed executor task threw an exception");
        }
        task = {};
        {
            std::lock_guard lock(state->mu);
            state->in_task = false;
            state->task_threw = threw;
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
    bool in_flight = false;
    {
        std::lock_guard lock(state_->mu);
        state_->stop = true;
        in_flight = state_->request || state_->in_task;
    }
    state_->cv.notify_all();
    // A task that is still running (or was already timed out) cannot be
    // cancelled safely and its worker keeps the shared State (and its captured
    // backend/result) alive; never block destruction waiting for it.
    if (in_flight || state_->unresponsive.load(std::memory_order_acquire))
        return;
    std::unique_lock lock(state_->mu);
    state_->cv.wait_for(lock, std::chrono::milliseconds(100),
                        [&] { return state_->worker_exited; });
}

TimedExecutor::RunResult TimedExecutor::run_result(std::function<void()> task) {
    std::lock_guard call_lock(caller_mu_);
    // Never clobber an in-flight asynchronous request's task slot/reply; the
    // synchronous path is only a fallback for channels without async polling.
    if (async_active_)
        return RunResult::Stopped;
    if (state_->unresponsive.load(std::memory_order_acquire))
        return RunResult::Timeout;
    std::unique_lock lock(state_->mu);
    if (state_->stop || !task)
        return RunResult::Stopped;
    state_->task = std::move(task);
    state_->request = true;
    state_->reply = false;
    state_->task_threw = false;
    state_->cv.notify_all();
    const bool answered = state_->cv.wait_for(lock, timeout_, [&] {
        return state_->reply || state_->stop;
    });
    if (!answered) {
        if (!state_->unresponsive.exchange(true, std::memory_order_acq_rel))
            errorf("{} timed out after {} ms; the native call is detached and hardware state "
                   "may be uncertain, refusing further calls",
                   label_, timeout_.count());
        return RunResult::Timeout;
    }
    if (!state_->reply)
        return RunResult::Stopped;
    return state_->task_threw ? RunResult::TaskException : RunResult::Ok;
}

bool TimedExecutor::run(std::function<void()> task) {
    return run_result(std::move(task)) == RunResult::Ok;
}

TimedExecutor::AsyncStart TimedExecutor::start_async(std::function<void()> task) {
    std::lock_guard call_lock(caller_mu_);
    if (async_active_)
        return AsyncStart::Busy;
    if (!task || state_->unresponsive.load(std::memory_order_acquire))
        return AsyncStart::Unavailable;
    {
        std::unique_lock lock(state_->mu);
        if (state_->stop)
            return AsyncStart::Unavailable;
        if (state_->request || state_->in_task)
            return AsyncStart::Busy;
        // A reply left by an abandoned/timed-out call is no longer needed once
        // its worker is idle again; clear it before queuing the next request.
        state_->reply = false;
        state_->task_threw = false;
        state_->task = std::move(task);
        state_->request = true;
    }
    async_active_ = true;
    async_deadline_ = std::chrono::steady_clock::now() + timeout_;
    state_->cv.notify_all();
    return AsyncStart::Started;
}

TimedExecutor::AsyncPoll TimedExecutor::poll_async() {
    std::lock_guard call_lock(caller_mu_);
    if (!async_active_)
        return AsyncPoll::Idle;
    std::unique_lock lock(state_->mu);
    if (state_->stop) {
        async_active_ = false;
        return AsyncPoll::Stopped;
    }
    if (state_->reply && !state_->request && !state_->in_task) {
        const bool threw = state_->task_threw;
        state_->reply = false;
        state_->task_threw = false;
        async_active_ = false;
        return threw ? AsyncPoll::TaskException : AsyncPoll::Ok;
    }
    if (std::chrono::steady_clock::now() >= async_deadline_) {
        async_active_ = false;
        if (!state_->unresponsive.exchange(true, std::memory_order_acq_rel))
            errorf("{} timed out after {} ms; the native call is detached and hardware state "
                   "may be uncertain, refusing further calls",
                   label_, timeout_.count());
        return AsyncPoll::Timeout;
    }
    return AsyncPoll::Pending;
}

bool TimedExecutor::unresponsive() const {
    return state_->unresponsive.load(std::memory_order_acquire);
}

bool TimedExecutor::try_recover() {
    std::lock_guard call_lock(caller_mu_);
    if (!state_->unresponsive.load(std::memory_order_acquire))
        return true;
    {
        std::lock_guard lock(state_->mu);
        if (state_->in_task || state_->request)
            return false; // the timed-out native call is still running
        state_->reply = false;
        state_->task_threw = false;
        state_->task = {};
        state_->unresponsive.store(false, std::memory_order_release);
    }
    logf("{}: previous timed-out call returned and the worker is idle; latch cleared", label_);
    return true;
}

} // namespace cfc
