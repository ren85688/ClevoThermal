#include "ec_timeout.hpp"

#include "log.hpp"

#include <atomic>
#include <condition_variable>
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
    EcOp op = EcOp::Init;
    int fan = 0;
    int value = 0;
};

struct Reply {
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
    Request request{};
    Reply reply{};
    std::atomic<bool> unresponsive{false};
};

Reply execute(IEc& inner, const Request& request) {
    Reply reply;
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
        Reply reply = execute(*inner, request);
        {
            std::lock_guard lock(state->mu);
            state->reply = std::move(reply);
            state->reply_ready = true;
        }
        state->cv.notify_all();
    }
}

class TimedEc final : public IEc {
public:
    TimedEc(std::unique_ptr<IEc> inner, std::chrono::milliseconds timeout)
        : timeout_(timeout) {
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
        if (!transact({EcOp::Init, 0, 0}, reply)) {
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
        return transact({EcOp::SetSpeed, fan, percent}, reply) ? reply.code : kEcTimeout;
    }

    int set_auto(int fan) override {
        std::lock_guard call_lock(call_mu_);
        Reply reply;
        return transact({EcOp::SetAuto, fan, 0}, reply) ? reply.code : kEcTimeout;
    }

    bool read_rpms(int* fan1_rpm, int* fan2_rpm) override {
        if (!fan1_rpm || !fan2_rpm)
            return false;
        *fan1_rpm = -1;
        *fan2_rpm = -1;
        std::lock_guard call_lock(call_mu_);
        Reply reply;
        if (!transact({EcOp::ReadRpms, 0, 0}, reply))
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

    const char* backend() const override { return backend_.c_str(); }

private:
    bool transact(const Request& request, Reply& reply) {
        if (state_->unresponsive.load(std::memory_order_acquire))
            return false;
        std::unique_lock lock(state_->mu);
        if (state_->stop || (state_->inner && state_->inner->unresponsive()))
            return false;
        state_->request = request;
        state_->request_ready = true;
        state_->reply_ready = false;
        state_->cv.notify_all();
        const bool answered = state_->cv.wait_for(lock, timeout_, [&] {
            return state_->reply_ready || state_->stop;
        });
        if (!answered) {
            if (!state_->unresponsive.exchange(true, std::memory_order_acq_rel))
                errorf("EC {} operation timed out after {} ms; hardware state is uncertain, "
                       "refusing further EC operations",
                       op_name(request.op), timeout_.count());
            return false;
        }
        if (!state_->reply_ready)
            return false;
        reply = state_->reply;
        return true;
    }

    std::shared_ptr<State> state_;
    std::string backend_;
    std::chrono::milliseconds timeout_;
    std::mutex call_mu_;
};

} // namespace

std::unique_ptr<IEc> make_timed_ec(std::unique_ptr<IEc> inner,
                                   std::chrono::milliseconds timeout) {
    return std::make_unique<TimedEc>(std::move(inner), timeout);
}

} // namespace cfc
