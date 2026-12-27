// Fan control through the BIOS WMI method interface (no third-party driver).
#include "ec.hpp"
#include "ec_timeout.hpp"
#include "ec_wmi.hpp"

#include "log.hpp"
#include "wmi_acpi.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <thread>

namespace cfc {
namespace {

using clock = std::chrono::steady_clock;

// A write is considered applied when the readback is within this many duty
// steps; the EC rounds and refreshes lazily.
constexpr int kDutyTolerance = 8;

// A single set_duty failure is retried on the next control cycle; two in a row
// mean the BIOS is refusing the write and the fans must be handed back.
constexpr int kMaxWriteFailures = 2;

class WmiEc final : public IEc {
public:
    WmiEc(WmiEcIo io, WmiEcTiming timing)
        : io_(io),
          apply_delay_(timing.apply_delay),
          retry_delay_(timing.retry_delay),
          set_auto_budget_(timing.set_auto_budget),
          set_auto_poll_(timing.set_auto_poll),
          coalesce_window_(timing.coalesce_window) {}

    ~WmiEc() override { stop(); }

    bool init(std::string* err) override {
        std::lock_guard lock(mu_);
        if (inited_)
            return true;

        std::string why;
        if (!io_.open(&why)) {
            if (err)
                *err = why;
            return false;
        }
        for (int fan = 1; fan <= 2; fan++) {
            wmi::FanInfo info;
            if (!io_.read_fan_info(fan, &info) || info.duty < 0) {
                if (err) {
                    if (io_timeout())
                        *err = "WMI 风扇接口调用超时（底层 ACPI WMI 调用超过 3 s，硬件状态不确定）";
                    else
                        *err = "WMI 风扇接口无响应（BIOS 没有 WMBB 方法或方法号不匹配）";
                }
                return false;
            }
            // Method 0x68 writes all four fans at once, so both duty slots must
            // hold a real value from the first write on.
            duty_[fan - 1] = info.duty;
        }

        inited_ = true;
        running_ = true;
        worker_ = std::thread([this] { watchdog(); });
        log("WMI fan backend ready (BIOS WMBB, no driver)");
        return true;
    }

    int set_speed(int fan, int percent) override {
        if (fan != 1 && fan != 2)
            return -1;
        if (percent < 0 || percent > 100)
            return -1;
        return set_speed_impl(fan, percent, -1);
    }

    bool supports_speed_pair() const override { return true; }

    int set_speed_pair(int first, int second) override {
        if (first < 0 || first > 100 || second < 0 || second > 100)
            return -1;
        return set_speed_impl(0, first, second);
    }

    int set_speed_impl(int fan, int percent, int second) {
        std::unique_lock<std::timed_mutex> lock(mu_);
        clear_recovered_timeout_locked();
        // After a bounded write burst, stop accepting newer targets until the
        // last duty has had time to settle and its readback is checked. This
        // retains the quiet-window comparison without starving verification.
        if (wrote_ && clock::now() >= verify_by_) {
            wake_cv_.notify_all();
            wake_cv_.wait(lock, [&] { return !running_ || failed_ || !wrote_; });
        }
        if (!running_ || failed_)
            return -1;
        if (auto_mode_[0] || auto_mode_[1] || auto_pending_[0] || auto_pending_[1])
            return -1; // a partial/pending auto hand-off cannot be safely mixed with 0x68
        const int raw = percent * 255 / 100;

        // Method 0x68 writes both duty slots (and mirrors fan 2 to fans 3/4) in
        // one WMI call. Both fan threads normally react to the same snapshot
        // within microseconds of each other; the first caller waits a short
        // coalescing window so the second fan's request joins the same write
        // instead of sending a second whole-group command with stale data for
        // the other fan. Joining never overwrites the other fan's latest value:
        // each request only updates its own slot of batch_want_.
        const bool leader = !batch_active_;
        if (leader) {
            batch_active_ = true;
            ++batch_generation_;
            batch_want_[0] = duty_[0];
            batch_want_[1] = duty_[1];
            batch_deadline_ = clock::now() + coalesce_window_;
        }
        const std::uint64_t my_gen = batch_generation_;
        if (fan == 0) {
            batch_want_[0] = raw;
            batch_want_[1] = second * 255 / 100;
        } else {
            batch_want_[fan - 1] = raw;
        }
        if (batch_want_[0] < 0 || batch_want_[1] < 0) {
            if (leader) {
                batch_active_ = false;
                batch_done_gen_ = my_gen;
                batch_done_ok_ = false;
                batch_cv_.notify_all();
            }
            return -1;
        }
        if (!leader) {
            batch_cv_.wait(lock, [&] { return batch_done_gen_ == my_gen; });
            return batch_done_ok_ ? 0 : -1;
        }

        while (clock::now() < batch_deadline_)
            batch_cv_.wait_until(lock, batch_deadline_);
        const int next0 = batch_want_[0];
        const int next1 = batch_want_[1];
        const bool ok = io_.set_duty(next0, next1);
        batch_active_ = false;
        batch_done_gen_ = my_gen;
        batch_done_ok_ = ok;
        if (!ok) {
            note_write_failure("set duty");
            batch_cv_.notify_all();
            wake_cv_.notify_all();
            return -1;
        }
        write_failures_ = 0;
        duty_[0] = next0;
        duty_[1] = next1;
        manual_touched_[0] = true;
        manual_touched_[1] = true;
        read_failures_ = 0;
        if (!wrote_)
            verify_by_ = clock::now() + std::chrono::seconds(2);
        wrote_ = true;
        strikes_ = 0;
        repair_attempted_ = false;
        // A newer write always pushes the verification out: the readback is
        // only compared with the latest duty once no write has happened for
        // apply_delay_ (see watchdog()). That keeps a slew-limited ramp, which
        // writes every tick, from being compared against a stale duty.
        // Measure settling from completed I/O, not from before a slow write.
        next_check_at_ = clock::now() + apply_delay_;
        batch_cv_.notify_all();
        wake_cv_.notify_all();
        return 0;
    }

    int set_auto(int fan) override {
        if (fan != 1 && fan != 2)
            return -1;
        note_auto_state(fan, AutoHandBackState::NotSent);
        const auto deadline = clock::now() + set_auto_budget_;
        std::unique_lock<std::timed_mutex> lock(mu_, std::defer_lock);
        if (!lock.try_lock_until(deadline)) {
            errorf("WMI set_auto(fan {}): backend lock not acquired within {} ms",
                   fan, set_auto_budget_.count());
            return -1;
        }
        clear_recovered_timeout_locked();
        // Let an in-flight coalesced duty write finish first so duty_[fan-1]
        // is the last applied manual value when the hand-back baseline is read.
        while (batch_active_ && clock::now() < deadline)
            batch_cv_.wait_until(lock, deadline);
        if (batch_active_) {
            errorf("WMI set_auto(fan {}): a duty write was still pending within {} ms", fan,
                   set_auto_budget_.count());
            return -1;
        }
        if (clock::now() >= deadline) {
            errorf("WMI set_auto(fan {}): budget exhausted before the write", fan);
            return -1;
        }
        // Method 0x69 has no direct Auto state field in the WMBB interface:
        // io_.read_auto_mode is null in production. Record each stage so
        // callers can tell "not sent" / "sent but not accepted" / "accepted,
        // verification pending" from the final verification outcome.
        note_auto_state(fan, AutoHandBackState::CommandSent);
        const bool ok = io_.set_auto(fan == 1 ? 0x1u : 0x2u);
        if (!ok) {
            wake_cv_.notify_all();
            return -1;
        }
        if (manual_touched_[fan - 1]) {
            note_auto_state(fan, AutoHandBackState::CommandAccepted);
            // The BIOS returns the method id even when the write was skipped
            // (ECOK=0), so a successful interface call proves nothing. A duty
            // change away from the last manual duty is also NOT direct proof:
            // an Auto curve can land near the old duty, EC may not have
            // switched, or another actor may have changed duty. Only a
            // reliable direct status field (read_auto_mode) can confirm Auto;
            // without one, duty movement is reported as InferredByDuty with
            // kEcAutoInferred and the pending hand-back protection is kept.
            const int manual_duty = duty_[fan - 1];
            auto_pending_[fan - 1] = true;
            auto_mode_[fan - 1] = false;
            // Stop the watchdog from verifying the old manual duty while the EC
            // is being handed back: its readback may legitimately change to the
            // auto value, which is not a manual-write mismatch. The saved duty_
            // baseline is kept for the confirmation comparison above.
            wrote_ = false;
            bool direct_confirmed = false;
            bool known_manual = false;
            bool duty_moved = false;
            for (int attempt = 0; attempt < 5 && clock::now() < deadline; ++attempt) {
                const int direct_mode = io_.read_auto_mode ? io_.read_auto_mode(fan) : -1;
                if (direct_mode == 1) {
                    direct_confirmed = true;
                    break;
                }
                if (direct_mode == 0)
                    known_manual = true;
                wmi::FanInfo info;
                if (io_.read_fan_info(fan, &info)) {
                    if (info.duty >= 0 && std::abs(info.duty - manual_duty) > kDutyTolerance) {
                        duty_moved = true;
                        // Without a direct status field there is nothing more
                        // this call can prove: classify as indirect evidence
                        // now instead of pretending a confirmed hand-back.
                        if (!io_.read_auto_mode)
                            break;
                    }
                } else if (io_.unresponsive && io_.unresponsive()) {
                    break;
                }
                const auto remain = deadline - clock::now();
                if (attempt < 4 && remain > std::chrono::milliseconds(0)) {
                    const auto slice = remain < set_auto_poll_ ? remain : set_auto_poll_;
                    std::this_thread::sleep_for(slice);
                }
            }
            if (direct_confirmed) {
                // Confirmed by the direct state field: only now finish the
                // hand-off and drop the baseline.
                note_auto_state(fan, AutoHandBackState::DirectConfirmed);
                manual_touched_[fan - 1] = false;
                auto_pending_[fan - 1] = false;
                auto_mode_[fan - 1] = true;
                duty_[fan - 1] = -1;
                wrote_ = false;
                write_failures_ = 0;
                read_failures_ = 0;
                strikes_ = 0;
                repair_attempted_ = false;
                wake_cv_.notify_all();
                return 0;
            }
            wake_cv_.notify_all();
            if (io_.unresponsive && io_.unresponsive()) {
                note_auto_state(fan, AutoHandBackState::Unconfirmed);
                errorf("WMI set_auto(fan {}) accepted but the timeout latch prevented readback "
                       "confirmation; EC auto state is unconfirmed (fan may still be manual)",
                       fan);
                return -1;
            }
            if (duty_moved && !known_manual) {
                note_auto_state(fan, AutoHandBackState::InferredByDuty);
                logf("WMI set_auto(fan {}): duty moved away from manual duty {} within {} steps, "
                     "but WMBB has no direct Auto/Manual state field; EC auto hand-back is only "
                     "inferred (not confirmed; hand-back protection kept)",
                     fan, manual_duty, kDutyTolerance);
                return kEcAutoInferred;
            }
            note_auto_state(fan, AutoHandBackState::Unconfirmed);
            errorf("WMI set_auto(fan {}) accepted; readback stayed within {} duty steps of the "
                   "manual duty {} within the {} ms budget; EC auto hand-back is unconfirmed "
                   "(pending confirmation on retry)",
                   fan, kDutyTolerance, manual_duty, set_auto_budget_.count());
            return kEcAutoUnconfirmed;
        }
        note_auto_state(fan, AutoHandBackState::CommandAccepted);
        auto_pending_[fan - 1] = false;
        auto_mode_[fan - 1] = true;
        duty_[fan - 1] = -1;
        wrote_ = false;
        read_failures_ = 0;
        strikes_ = 0;
        repair_attempted_ = false;
        write_failures_ = 0;
        wake_cv_.notify_all();
        return 0;
    }

    // WMI method 0x0C goes through wmi::invoke(), whose single global
    // supervisor and caller_mu are shared with fan control (0x63/0x64 readback,
    // 0x68 duty write, 0x69 auto). A slow 0x0C call would stall writes up to the
    // 3 s native deadline, and a 0x0C timeout latches the whole WMI transport as
    // unresponsive. RPM is display-only, so this backend does not provide it:
    // callers show "--" and fan control keeps the transport exclusively.
    bool supports_rpm() const override { return false; }

    bool read_rpms(int* fan1_rpm, int* fan2_rpm) override {
        if (fan1_rpm)
            *fan1_rpm = -1;
        if (fan2_rpm)
            *fan2_rpm = -1;
        // Never call io_.read_device here; see supports_rpm().
        return false;
    }

    const char* backend() const override { return "WMI"; }
    AutoHandBackState auto_hand_back_state(int fan) const override {
        if (fan != 1 && fan != 2)
            return AutoHandBackState::Unconfirmed;
        return auto_state_[fan - 1].load(std::memory_order_acquire);
    }
    bool unresponsive() const override {
        return io_timeout() || failed_latched_.load(std::memory_order_acquire);
    }
    EcFault fault_kind() const override {
        // A native WMI timeout is the more fundamental condition: while the
        // underlying interface is unresponsive it must never be masked by a
        // soft readback/write latch raised from its failed calls.
        if (io_timeout())
            return EcFault::Timeout;
        if (failed_latched_.load(std::memory_order_acquire))
            return failed_reason_.load(std::memory_order_acquire);
        return EcFault::None;
    }

private:
    bool io_timeout() const { return io_.unresponsive && io_.unresponsive(); }
    void note_auto_state(int fan, AutoHandBackState state) {
        auto_state_[fan - 1].store(state, std::memory_order_release);
    }

    // A timeout latch belongs to the underlying WMI session: once that session
    // becomes responsive again, the timeout-induced backend stop is cleared so
    // later writes may be attempted. Soft latches (VerifyMismatch/ReadbackFailed/
    // WriteFailed) are permanent for this backend instance.
    void clear_recovered_timeout_locked() {
        if (timeout_latched_ && !io_timeout()) {
            timeout_latched_ = false;
            failed_ = false;
            log("WMI fan backend timeout recovered; manual control re-enabled");
        }
    }

    void stop() {
        {
            std::lock_guard lock(mu_);
            running_ = false;
        }
        wake_cv_.notify_all();
        batch_cv_.notify_all();
        if (worker_.joinable())
            worker_.join();
        std::lock_guard lock(mu_);
        inited_ = false;
    }

    void latch_timeout_locked(const char* why) {
        if (!timeout_latched_)
            errorf("WMI fan backend stopped: native WMI timeout ({}); handing fans back to EC auto",
                   why);
        timeout_latched_ = true;
        failed_ = true;
        wrote_ = false;
        strikes_ = 0;
        repair_attempted_ = false;
        if (io_.set_auto)
            io_.set_auto(0x0F);
        wake_cv_.notify_all();
    }

    void latch_failed(const char* why, EcFault kind) {
        // Reason first: a reader that observes failed_latched_ (release/acquire)
        // must also see the reason that caused it.
        failed_reason_.store(kind, std::memory_order_release);
        failed_latched_.store(true, std::memory_order_release);
        failed_ = true;
        wrote_ = false;
        strikes_ = 0;
        repair_attempted_ = false;
        errorf("WMI fan backend latched failed ({}); restoring EC auto", why);
        if (io_.set_auto)
            io_.set_auto(0x0F);
        wake_cv_.notify_all();
    }

    // A single write failure is retried by the control loop on its next tick;
    // only consecutive failures latch the backend and hand the fans back.
    void note_write_failure(const char* what) {
        if (io_timeout()) {
            errorf("WMI fan write failed ({}): native WMI operation timed out", what);
            latch_timeout_locked(what);
            return;
        }
        ++write_failures_;
        if (write_failures_ < kMaxWriteFailures) {
            errorf("WMI fan write failed ({}), attempt {}/{}; will retry on the next control cycle",
                   what, write_failures_, kMaxWriteFailures);
            return;
        }
        write_failures_ = 0;
        latch_failed(what, EcFault::WriteFailed);
    }

    // The BIOS returns the method id even when it skipped the write (ECOK=0),
    // so a write is only trusted after a readback matches. The EC applies a new
    // duty promptly, so the readback must be compared with the MOST RECENT
    // written duty - and only after the write stream has been quiet for
    // apply_delay_. A slew-limited ramp writes every tick; comparing the
    // readback against a sample older than a fixed delay (the previous design)
    // compared the newest applied duty against a 450-650 ms old one, which at
    // 10 %/s differs by 10-17 raw steps (tolerance 8) and latched the backend
    // on every ramp ("EC backend is unresponsive after an operation timeout").
    void watchdog() {
        std::unique_lock<std::timed_mutex> lock(mu_);
        while (running_) {
            clear_recovered_timeout_locked();
            // No verification is needed until a write is pending. Waiting on
            // the condition variable also lets stop() join immediately.
            if (failed_ || !wrote_ || batch_active_) {
                wake_cv_.wait(lock);
                continue;
            }
            const auto now = clock::now();
            if (now < next_check_at_) {
                wake_cv_.wait_until(lock, next_check_at_);
                continue;
            }
            if (duty_[0] < 0 || duty_[1] < 0) {
                // A fan was handed back to auto while a write was pending:
                // there is no manual duty left to verify.
                wrote_ = false;
                wake_cv_.notify_all();
                continue;
            }
            const int want1 = duty_[0];
            const int want2 = duty_[1];
            wmi::FanInfo i1, i2;
            if (!io_.read_fan_info(1, &i1) || !io_.read_fan_info(2, &i2)) {
                if (io_timeout()) {
                    // The native call timed out: report and latch it as a
                    // timeout rather than counting it as a duty mismatch or a
                    // generic readback failure.
                    errorf("WMI duty readback failed: native WMI operation timed out "
                           "(not a readback mismatch)");
                    latch_timeout_locked("duty readback timeout");
                } else if (++read_failures_ >= 2) {
                    read_failures_ = 0;
                    latch_failed("duty readback failed twice", EcFault::ReadbackFailed);
                } else {
                    next_check_at_ = clock::now() + retry_delay_;
                }
                continue;
            }
            read_failures_ = 0;
            const bool ok1 = i1.duty >= 0 && std::abs(i1.duty - want1) <= kDutyTolerance;
            const bool ok2 = i2.duty >= 0 && std::abs(i2.duty - want2) <= kDutyTolerance;
            const auto checked_at = clock::now();
            if (ok1 && ok2) {
                // The latest write has been applied. Any later set_speed arms
                // a fresh verification window.
                strikes_ = 0;
                repair_attempted_ = false;
                wrote_ = false;
                wake_cv_.notify_all();
                continue;
            }
            if (++strikes_ < 2) {
                next_check_at_ = checked_at + retry_delay_;
                continue;
            }
            strikes_ = 0;
            if (!repair_attempted_) {
                // Before latching, re-send the same duty once: a single dropped
                // write looks identical to a fan that refuses manual control.
                repair_attempted_ = true;
                if (io_.set_duty(want1, want2)) {
                    next_check_at_ = clock::now() + apply_delay_;
                } else if (io_timeout()) {
                    errorf("WMI duty repair write failed: native WMI operation timed out");
                    latch_timeout_locked("duty repair write timeout");
                } else {
                    next_check_at_ = checked_at + retry_delay_;
                }
                continue;
            }
            errorf("WMI duty readback mismatch (want {}/{}, got {}/{}); restoring EC auto",
                   want1, want2, i1.duty, i2.duty);
            latch_failed("duty readback mismatch", EcFault::VerifyMismatch);
        }
    }

    WmiEcIo io_;
    clock::time_point verify_by_{};
    std::chrono::milliseconds apply_delay_;
    std::chrono::milliseconds retry_delay_;
    std::chrono::milliseconds set_auto_budget_;
    std::chrono::milliseconds set_auto_poll_;
    std::chrono::milliseconds coalesce_window_;
    std::timed_mutex mu_;
    std::condition_variable_any wake_cv_;
    std::condition_variable_any batch_cv_;
    std::thread worker_;
    bool running_ = false;
    bool inited_ = false;
    bool failed_ = false;
    bool wrote_ = false;
    bool timeout_latched_ = false;
    int strikes_ = 0;
    bool repair_attempted_ = false;
    int read_failures_ = 0;
    int write_failures_ = 0;
    bool auto_mode_[2] = {false, false};
    std::atomic<AutoHandBackState> auto_state_[2]{
        AutoHandBackState::NotSent,
        AutoHandBackState::NotSent};
    // True when set_auto was accepted by the BIOS but the readback has not yet
    // confirmed that the fan left manual duty. While pending, set_speed must
    // refuse writes and a retry must repeat the full confirmation.
    bool auto_pending_[2] = {false, false};
    // True once set_speed wrote a manual duty for the fan; set_auto only needs
    // a readback confirmation for fans that were actually taken over. It stays
    // true while the hand-back is pending/unconfirmed so the comparison
    // baseline (duty_) is preserved across retries.
    bool manual_touched_[2] = {false, false};
    std::atomic<bool> failed_latched_{false};
    std::atomic<EcFault> failed_reason_{EcFault::None};
    int duty_[2] = {-1, -1};
    clock::time_point next_check_at_{};
    // Coalesced whole-group duty write state (see set_speed).
    bool batch_active_ = false;
    std::uint64_t batch_generation_ = 0;
    std::uint64_t batch_done_gen_ = 0;
    bool batch_done_ok_ = false;
    int batch_want_[2] = {-1, -1};
    clock::time_point batch_deadline_{};
};

} // namespace

std::unique_ptr<IEc> make_wmi_ec() {
    WmiEcIo io{&wmi::open,       &wmi::read_fan_info, &wmi::read_device,
               &wmi::set_duty,  &wmi::set_auto,       &wmi::unresponsive};
    return make_wmi_ec_with_io(io, WmiEcTiming{});
}

std::unique_ptr<IEc> make_wmi_ec_with_io(WmiEcIo io, WmiEcTiming timing) {
    return std::make_unique<WmiEc>(io, timing);
}

} // namespace cfc