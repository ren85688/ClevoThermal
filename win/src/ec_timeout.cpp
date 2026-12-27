#include "ec_timeout.hpp"

#include "log.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

namespace cfc {
namespace {

enum class EcOp { Init, SetSpeed, SetSpeedPair, SetAuto, ReadRpms };

const char* op_name(EcOp op) {
    switch (op) {
    case EcOp::Init:
        return "init";
    case EcOp::SetSpeed:
        return "set_speed";
    case EcOp::SetSpeedPair:
        return "set_speed_pair";
    case EcOp::SetAuto:
        return "set_auto";
    case EcOp::ReadRpms:
        return "read_rpms";
    }
    return "unknown";
}

struct Request {
    std::uint64_t id = 0;
    EcOp op = EcOp::Init;
    int fan = 0;
    int value = 0;
};

struct Reply {
    std::uint64_t id = 0;
    bool success = false;
    int code = -1;
    int rpm1 = -1;
    int rpm2 = -1;
    std::string error;
};

struct State {
    // Shared with in-flight workers (including the detached RPM worker): a
    // blocked inner call keeps its backend alive even after the timed wrapper
    // is destroyed. State is released when the last worker exits.
    std::shared_ptr<IEc> inner;
    std::mutex mu;
    std::condition_variable cv;
    bool stop = false;
    bool request_ready = false;
    bool reply_ready = false;
    bool in_task = false;
    bool worker_exited = false;
    std::uint64_t reply_id = 0;
    Request request{};
    Reply reply{};
    // Independent one-slot RPM channel (own worker, never queues behind a
    // blocked duty write / set_auto call and never blocks them).
    bool rpm_request_ready = false;
    bool rpm_reply_ready = false;
    bool rpm_in_task = false;
    bool rpm_worker_exited = false;
    bool rpm_reply_success = false;
    bool rpm_reply_threw = false;
    std::uint64_t rpm_request_id = 0;
    std::uint64_t rpm_reply_id = 0;
    int rpm_reply_fan1 = -1;
    int rpm_reply_fan2 = -1;
    std::atomic<bool> unresponsive{false};
};

// Runs one request on the worker thread. Any exception thrown by a backend is
// turned into an ordinary failed reply (and logged) so the worker stays alive:
// an escaped exception would terminate the thread, lose the reply and make every
// later call - including the safety set_auto hand-back - wait for its deadline.
Reply execute(IEc& inner, const Request& request) {
    Reply reply;
    reply.id = request.id;
    try {
        switch (request.op) {
        case EcOp::Init:
            reply.success = inner.init(&reply.error);
            reply.code = reply.success ? 0 : -1;
            break;
        case EcOp::SetSpeed:
            reply.code = inner.set_speed(request.fan, request.value);
            reply.success = reply.code == 0;
            break;
        case EcOp::SetSpeedPair:
            reply.code = inner.set_speed_pair(request.fan, request.value);
            reply.success = reply.code == 0;
            break;
        case EcOp::SetAuto:
            reply.code = inner.set_auto(request.fan);
            reply.success = reply.code == 0;
            break;
        case EcOp::ReadRpms:
            reply.success = inner.read_rpms(&reply.rpm1, &reply.rpm2);
            reply.code = reply.success ? 0 : -1;
            break;
        }
    } catch (const std::exception& e) {
        reply = {};
        reply.id = request.id;
        reply.code = -1;
        reply.success = false;
        try {
            reply.error = std::string("EC operation exception: ") + e.what();
            errorf("EC {} operation threw an exception: {}", op_name(request.op), e.what());
        } catch (...) {
        }
    } catch (...) {
        reply = {};
        reply.id = request.id;
        reply.code = -1;
        reply.success = false;
        try {
            reply.error = "EC operation threw an unknown exception";
            errorf("EC {} operation threw an unknown exception", op_name(request.op));
        } catch (...) {
        }
    }
    return reply;
}

// This thread deliberately holds a shared_ptr to State and is detached. If a
// native call never returns, it can never safely join; process exit reclaims it,
// while all UI/control callers have already received kEcTimeout.
void io_worker(std::shared_ptr<State> state) {
    struct ExitGuard {
        std::shared_ptr<State> state;
        ~ExitGuard() {
            // `inner` lives with the shared State until every worker (main and
            // RPM) has exited, so concurrent unresponsive()/fault_kind() reads
            // never race with backend destruction.
            {
                std::lock_guard lock(state->mu);
                state->in_task = false;
                state->worker_exited = true;
            }
            state->cv.notify_all();
        }
    } exit_guard{state};

    for (;;) {
        Request request;
        std::shared_ptr<IEc> inner;
        {
            std::unique_lock lock(state->mu);
            state->cv.wait(lock, [&] { return state->stop || state->request_ready; });
            if (state->stop)
                return;
            request = state->request;
            state->request_ready = false;
            state->in_task = true;
            inner = state->inner;
        }
        Reply reply; // default: failed "backend no longer available"
        reply.id = request.id;
        if (inner) {
            reply = execute(*inner, request);
        } else {
            try {
                reply.error = "EC backend is no longer available";
            } catch (...) {
            }
        }
        // Drop the local backend reference before signaling the reply, so a
        // stopped executor can release the backend as soon as the worker exits.
        inner.reset();
        {
            std::lock_guard lock(state->mu);
            state->reply = std::move(reply);
            state->reply_id = request.id;
            state->reply_ready = true;
            state->in_task = false;
        }
        state->cv.notify_all();
    }
}

// Dedicated RPM polling worker. Runs read_rpms concurrently with duty writes
// (IEc backends serialize their own native calls where needed); a blocked
// tachometer read therefore never delays set_speed/set_auto on the main I/O
// worker and never blocks Control's sampler thread.
void rpm_worker(std::shared_ptr<State> state) {
    struct ExitGuard {
        std::shared_ptr<State> state;
        ~ExitGuard() {
            {
                std::lock_guard lock(state->mu);
                state->rpm_request_ready = false;
                state->rpm_in_task = false;
                state->rpm_worker_exited = true;
            }
            state->cv.notify_all();
        }
    } exit_guard{state};

    for (;;) {
        std::uint64_t id = 0;
        std::shared_ptr<IEc> inner;
        {
            std::unique_lock lock(state->mu);
            state->cv.wait(lock, [&] { return state->stop || state->rpm_request_ready; });
            if (state->stop)
                return;
            id = state->rpm_request_id;
            state->rpm_request_ready = false;
            state->rpm_in_task = true;
            inner = state->inner;
        }
        bool success = false;
        bool threw = false;
        int rpm1 = -1;
        int rpm2 = -1;
        if (inner) {
            try {
                success = inner->read_rpms(&rpm1, &rpm2);
            } catch (const std::exception& e) {
                threw = true;
                errorf("EC read_rpms operation threw an exception: {}", e.what());
            } catch (...) {
                threw = true;
                errorf("EC read_rpms operation threw an unknown exception");
            }
        }
        inner.reset();
        {
            std::lock_guard lock(state->mu);
            state->rpm_in_task = false;
            if (!state->stop) {
                state->rpm_reply_id = id;
                state->rpm_reply_success = success;
                state->rpm_reply_threw = threw;
                state->rpm_reply_fan1 = rpm1;
                state->rpm_reply_fan2 = rpm2;
                state->rpm_reply_ready = true;
            }
        }
        state->cv.notify_all();
        if (threw && state->stop)
            return;
    }
}

class TimedEc final : public IEc, public IAsyncRpmEc {
public:
    TimedEc(std::unique_ptr<IEc> inner, std::chrono::milliseconds timeout)
        : timeout_(timeout),
          // The safety hand-back gets a much longer budget than ordinary
          // operations so a slow-but-progressing WmiEc::set_auto (bounded by
          // its own deadline, ~14 s worst case) can finish instead of being cut
          // off half-way. This is still a hard bound: a truly stuck backend
          // returns kEcTimeout.
          auto_timeout_(std::max(timeout, kDefaultEcAutoTimeout)) {
        state_ = std::make_shared<State>();
        backend_ = inner->backend();
        grouped_writes_ = inner->supports_speed_pair();
        state_->inner = std::shared_ptr<IEc>(std::move(inner));
        std::thread([state = state_] { io_worker(state); }).detach();
        std::thread([state = state_] { rpm_worker(state); }).detach();
    }

    ~TimedEc() override {
        std::shared_ptr<IEc> inner;
        bool in_flight = false;
        {
            std::lock_guard lock(state_->mu);
            inner = state_->inner;
            in_flight = state_->request_ready || state_->in_task || state_->rpm_request_ready ||
                        state_->rpm_in_task;
            state_->stop = true;
        }
        state_->cv.notify_all();
        // A still-running backend call keeps the shared State (and its shared
        // backend reference) alive via the detached worker; never block reload
        // or process exit waiting for a call that cannot be cancelled. Only a
        // completely idle wrapper waits briefly so the backend (and WMI's
        // watchdog thread) is normally released before the next open.
        if (state_->unresponsive.load(std::memory_order_acquire) || in_flight)
            return;
        bool inner_unresponsive = false;
        if (inner)
            inner_unresponsive = inner->unresponsive();
        if (inner_unresponsive)
            return;
        std::unique_lock lock(state_->mu);
        state_->cv.wait_for(lock, std::chrono::milliseconds(250), [&] {
            return state_->worker_exited && state_->rpm_worker_exited;
        });
    }

    bool init(std::string* err) override {
        std::lock_guard call_lock(call_mu_);
        Reply reply;
        if (!transact({0, EcOp::Init, 0, 0}, reply, timeout_, false)) {
            if (state_->unresponsive.load(std::memory_order_acquire)) {
                if (err)
                    *err = "EC 初始化超时；后端可能卡死，硬件状态不确定";
            } else {
                if (err)
                    *err = "EC 初始化被中止";
            }
            return false;
        }
        if (!reply.success && err)
            *err = reply.error;
        return reply.success;
    }

    int set_speed(int fan, int percent) override {
        if (fan < 1 || fan > 2 || percent < 0 || percent > 100)
            return -1;
        if (!grouped_writes_)
            return speed_transaction(EcOp::SetSpeed, fan, percent);

        // Coalesce before taking call_mu_: the serialized I/O worker otherwise
        // cannot see two concurrent fan requests in the backend's own window.
        std::unique_lock lock(speed_mu_);
        while (speed_batch_ && (speed_batch_->sealed ||
                               speed_batch_->values[fan - 1] >= 0))
            speed_cv_.wait(lock, [&] { return !speed_batch_; });
        const bool leader = !speed_batch_;
        if (leader)
            speed_batch_ = std::make_shared<SpeedBatch>();
        const auto batch = speed_batch_;
        batch->values[fan - 1] = percent;
        speed_cv_.notify_all();
        if (!leader) {
            speed_cv_.wait(lock, [&] { return batch->done; });
            return batch->result;
        }
        speed_cv_.wait_for(lock, std::chrono::milliseconds(5), [&] {
            return batch->values[0] >= 0 && batch->values[1] >= 0;
        });
        batch->sealed = true;
        const int first = batch->values[0], second = batch->values[1];
        lock.unlock();
        const int result = first >= 0 && second >= 0
                               ? speed_transaction(EcOp::SetSpeedPair, first, second)
                               : speed_transaction(EcOp::SetSpeed, fan, percent);
        lock.lock();
        batch->result = result;
        batch->done = true;
        speed_batch_.reset();
        speed_cv_.notify_all();
        return result;
    }

    int speed_transaction(EcOp op, int first, int second) {
        std::lock_guard call_lock(call_mu_);
        Reply reply;
        return transact({0, op, first, second}, reply, timeout_, false) ? reply.code
                                                                       : kEcTimeout;
    }

    int set_auto(int fan) override {
        std::lock_guard call_lock(call_mu_);
        Reply reply;
        // Safety hand-back is never refused just because an earlier ordinary
        // operation timed out. The request is still queued to the same worker
        // and executes as soon as the stuck inner call (if any) returns; if the
        // backend is truly hung the dedicated auto budget still bounds the wait.
        if (!transact({0, EcOp::SetAuto, fan, 0}, reply, auto_timeout_, true))
            return kEcTimeout;
        return reply.code;
    }

    bool supports_rpm() const override {
        std::shared_ptr<IEc> inner;
        {
            std::lock_guard lock(state_->mu);
            inner = state_->inner;
        }
        return inner && inner->supports_rpm();
    }

    bool read_rpms(int* fan1_rpm, int* fan2_rpm) override {
        if (fan1_rpm)
            *fan1_rpm = -1;
        if (fan2_rpm)
            *fan2_rpm = -1;
        if (!fan1_rpm || !fan2_rpm)
            return false;
        if (!supports_rpm())
            return false; // backend has no isolated RPM channel; do not touch its transport
        std::lock_guard call_lock(call_mu_);
        Reply reply;
        if (!transact({0, EcOp::ReadRpms, 0, 0}, reply, timeout_, false))
            return false;
        *fan1_rpm = reply.rpm1;
        *fan2_rpm = reply.rpm2;
        return reply.success;
    }

    // Non-blocking RPM channel: does not take call_mu_ (which may be held for
    // a long set_speed/set_auto wait) and runs on the dedicated RPM worker.
    AsyncRpmStart start_read_rpms() override {
        std::lock_guard async_lock(rpm_mu_);
        if (rpm_active_)
            return AsyncRpmStart::Busy;
        if (state_->unresponsive.load(std::memory_order_acquire))
            return AsyncRpmStart::Unavailable;
        std::lock_guard lock(state_->mu);
        if (state_->stop)
            return AsyncRpmStart::Unavailable;
        if (!state_->inner || !state_->inner->supports_rpm())
            return AsyncRpmStart::Unavailable;
        if (state_->inner && state_->inner->unresponsive())
            return AsyncRpmStart::Unavailable;
        if (state_->rpm_request_ready || state_->rpm_in_task)
            return AsyncRpmStart::Busy;
        const std::uint64_t id = next_request_id_.fetch_add(1, std::memory_order_relaxed);
        state_->rpm_request_id = id;
        state_->rpm_request_ready = true;
        state_->rpm_reply_ready = false;
        rpm_active_ = true;
        rpm_id_ = id;
        rpm_deadline_ = std::chrono::steady_clock::now() + timeout_;
        state_->cv.notify_all();
        return AsyncRpmStart::Started;
    }

    AsyncRpmPoll poll_read_rpms(int* fan1_rpm, int* fan2_rpm) override {
        std::lock_guard async_lock(rpm_mu_);
        if (!rpm_active_)
            return AsyncRpmPoll::Idle;
        std::unique_lock lock(state_->mu);
        if (state_->stop) {
            rpm_active_ = false;
            return AsyncRpmPoll::Failed;
        }
        if (state_->rpm_reply_ready && state_->rpm_reply_id == rpm_id_) {
            const bool ok = state_->rpm_reply_success && !state_->rpm_reply_threw;
            if (fan1_rpm)
                *fan1_rpm = ok ? state_->rpm_reply_fan1 : -1;
            if (fan2_rpm)
                *fan2_rpm = ok ? state_->rpm_reply_fan2 : -1;
            state_->rpm_reply_ready = false;
            rpm_active_ = false;
            return ok ? AsyncRpmPoll::Ok : AsyncRpmPoll::Failed;
        }
        if (std::chrono::steady_clock::now() >= rpm_deadline_) {
            rpm_active_ = false;
            // RPM is a display-only auxiliary channel. A slow tachometer query
            // must not latch the whole EC backend (which would halt CPU fan
            // control and hand both fans to EC auto); the dedicated worker may
            // still be inside the native call, so start_read_rpms() returns
            // Busy until it returns and then resumes with a fresh request.
            errorf("EC read_rpms operation timed out after {} ms; tachometer display "
                   "temporarily unavailable while the native call finishes",
                   timeout_.count());
            return AsyncRpmPoll::Timeout;
        }
        return AsyncRpmPoll::Pending;
    }

    AutoHandBackState auto_hand_back_state(int fan) const override {
        std::shared_ptr<IEc> inner;
        {
            std::lock_guard lock(state_->mu);
            inner = state_->inner;
        }
        return inner ? inner->auto_hand_back_state(fan) : AutoHandBackState::Unconfirmed;
    }

    bool unresponsive() const override {
        if (state_->unresponsive.load(std::memory_order_acquire))
            return true;
        std::shared_ptr<IEc> inner;
        {
            std::lock_guard lock(state_->mu);
            inner = state_->inner;
        }
        return inner && inner->unresponsive();
    }

    // Only this wrapper's own expired deadline is a timeout; an inner backend
    // latch (for example a WMI duty readback mismatch) keeps its real cause.
    EcFault fault_kind() const override {
        if (state_->unresponsive.load(std::memory_order_acquire))
            return EcFault::Timeout;
        std::shared_ptr<IEc> inner;
        {
            std::lock_guard lock(state_->mu);
            inner = state_->inner;
        }
        return inner ? inner->fault_kind() : EcFault::None;
    }

    const char* backend() const override { return backend_.c_str(); }

private:
    bool transact(const Request& request, Reply& reply, std::chrono::milliseconds timeout,
                  bool allow_after_unresponsive) {
        if (!allow_after_unresponsive &&
            state_->unresponsive.load(std::memory_order_acquire))
            return false;
        std::unique_lock lock(state_->mu);
        if (state_->stop)
            return false;
        if (!allow_after_unresponsive && state_->inner && state_->inner->unresponsive())
            return false;
        const std::uint64_t id = next_request_id_.fetch_add(1, std::memory_order_relaxed);
        Request stamped = request;
        stamped.id = id;
        state_->request = stamped;
        state_->request_ready = true;
        state_->reply_ready = false;
        state_->cv.notify_all();
        const bool answered = state_->cv.wait_for(lock, timeout, [&] {
            return state_->stop ||
                   (state_->reply_ready && state_->reply_id == id);
        });
        if (!answered) {
            if (!state_->unresponsive.exchange(true, std::memory_order_acq_rel))
                errorf("EC {} operation timed out after {} ms; hardware state is uncertain, "
                       "refusing further ordinary EC operations",
                       op_name(request.op), timeout.count());
            return false;
        }
        if (state_->stop || state_->reply_id != id)
            return false;
        reply = state_->reply;
        return true;
    }

    std::shared_ptr<State> state_;
    std::string backend_;
    std::chrono::milliseconds timeout_;
    std::chrono::milliseconds auto_timeout_;
    std::atomic<std::uint64_t> next_request_id_{1};
    struct SpeedBatch {
        int values[2] = {-1, -1};
        bool sealed = false;
        bool done = false;
        int result = -1;
    };
    bool grouped_writes_ = false;
    std::mutex speed_mu_;
    std::condition_variable speed_cv_;
    std::shared_ptr<SpeedBatch> speed_batch_;
    std::mutex call_mu_;
    std::mutex rpm_mu_;
    bool rpm_active_ = false;
    std::uint64_t rpm_id_ = 0;
    std::chrono::steady_clock::time_point rpm_deadline_{};
};

} // namespace

std::unique_ptr<IEc> make_timed_ec(std::unique_ptr<IEc> inner,
                                   std::chrono::milliseconds timeout) {
    return std::make_unique<TimedEc>(std::move(inner), timeout);
}

} // namespace cfc