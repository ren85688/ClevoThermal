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

enum class EcOp { Init, SetSpeed, SetAuto, ReadRpms };

const char* op_name(EcOp op) {
    switch (op) {
    case EcOp::Init:
        return "init";
    case EcOp::SetSpeed:
        return "set_speed";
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
    std::unique_ptr<IEc> inner;
    std::mutex mu;
    std::condition_variable cv;
    bool stop = false;
    bool request_ready = false;
    bool reply_ready = false;
    bool worker_exited = false;
    std::uint64_t reply_id = 0;
    Request request{};
    Reply reply{};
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
            // `inner` is read by unresponsive()/transact()/the destructor from
            // other threads; reset it under the state lock so those reads never
            // race with the destruction of the backend.
            {
                std::lock_guard lock(state->mu);
                state->inner.reset();
                state->worker_exited = true;
            }
            state->cv.notify_all();
        }
    } exit_guard{state};

    for (;;) {
        Request request;
        IEc* inner = nullptr;
        {
            std::unique_lock lock(state->mu);
            state->cv.wait(lock, [&] { return state->stop || state->request_ready; });
            if (state->stop)
                return;
            request = state->request;
            state->request_ready = false;
            inner = state->inner.get();
        }
        Reply reply = inner ? execute(*inner, request) : Reply{};
        if (!inner) {
            reply.id = request.id;
            try {
                reply.error = "EC backend is no longer available";
            } catch (...) {
            }
        }
        {
            std::lock_guard lock(state->mu);
            state->reply = std::move(reply);
            state->reply_id = request.id;
            state->reply_ready = true;
        }
        state->cv.notify_all();
    }
}

class TimedEc final : public IEc {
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
        state_->inner = std::move(inner);
        std::thread([state = state_] { io_worker(state); }).detach();
    }

    ~TimedEc() override {
        bool inner_unresponsive = false;
        {
            std::lock_guard lock(state_->mu);
            inner_unresponsive = state_->inner && state_->inner->unresponsive();
            state_->stop = true;
        }
        state_->cv.notify_all();
        if (!state_->unresponsive.load(std::memory_order_acquire) && !inner_unresponsive) {
            // Healthy workers exit in microseconds and release the real backend
            // (including WMI's watchdog thread) before a reload opens another.
            std::unique_lock lock(state_->mu);
            state_->cv.wait_for(lock, timeout_ + std::chrono::milliseconds(250),
                                [&] { return state_->worker_exited; });
        }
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
        std::lock_guard call_lock(call_mu_);
        Reply reply;
        return transact({0, EcOp::SetSpeed, fan, percent}, reply, timeout_, false) ? reply.code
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

    bool read_rpms(int* fan1_rpm, int* fan2_rpm) override {
        if (!fan1_rpm || !fan2_rpm)
            return false;
        *fan1_rpm = -1;
        *fan2_rpm = -1;
        std::lock_guard call_lock(call_mu_);
        Reply reply;
        if (!transact({0, EcOp::ReadRpms, 0, 0}, reply, timeout_, false))
            return false;
        *fan1_rpm = reply.rpm1;
        *fan2_rpm = reply.rpm2;
        return reply.success;
    }

    bool unresponsive() const override {
        if (state_->unresponsive.load(std::memory_order_acquire))
            return true;
        std::lock_guard lock(state_->mu);
        return state_->inner && state_->inner->unresponsive();
    }

    // Only this wrapper's own expired deadline is a timeout; an inner backend
    // latch (for example a WMI duty readback mismatch) keeps its real cause.
    EcFault fault_kind() const override {
        if (state_->unresponsive.load(std::memory_order_acquire))
            return EcFault::Timeout;
        std::lock_guard lock(state_->mu);
        return state_->inner ? state_->inner->fault_kind() : EcFault::None;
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
        const std::uint64_t id = ++next_request_id_;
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
    std::uint64_t next_request_id_ = 0;
    std::mutex call_mu_;
};

} // namespace

std::unique_ptr<IEc> make_timed_ec(std::unique_ptr<IEc> inner,
                                   std::chrono::milliseconds timeout) {
    return std::make_unique<TimedEc>(std::move(inner), timeout);
}

} // namespace cfc