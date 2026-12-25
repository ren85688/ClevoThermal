// Fan control through the BIOS WMI method interface (no third-party driver).
#include "ec.hpp"
#include "ec_timeout.hpp"

#include "log.hpp"
#include "wmi_acpi.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <thread>

namespace cfc {
namespace {

using clock = std::chrono::steady_clock;

// Tach counts from method 0x0C are periods: RPM ~= constant / count. The
// constant was checked against the EC's own RPM readout on NH5xJNX; it only
// affects the displayed number, never the control law.
constexpr double kRpmNumerator = 1500000.0;

// A write is considered applied when the readback is within this many duty
// steps; the EC rounds and refreshes lazily.
constexpr int kDutyTolerance = 8;

// Total budget for one set_auto call, including waiting for the backend lock
// and the readback confirmation loop. Each native WMI call can still overrun
// by at most kNativeTimeout (3 s), so the hard worst case is ~14 s, safely
// below the outer TimedEc timeout (15 s) and far below its dedicated 25 s
// set_auto budget.
constexpr auto kSetAutoBudget = std::chrono::milliseconds(8000);

// Verification cadence while manual duty is applied. The first write of a
// batch schedules a check 1.5 s out and later writes never push it further, so
// a continuous ramp is still verified at a bounded interval.
constexpr auto kVerifyInterval = std::chrono::milliseconds(1500);
// A readback is compared against the duty written at least this long ago: the
// EC applies a new duty lazily, so comparing with the very latest write would
// produce false mismatches during a fast ramp.
constexpr auto kApplyDelay = std::chrono::milliseconds(450);
constexpr auto kRetryDelay = std::chrono::milliseconds(500);

// A single set_duty failure is retried on the next control cycle; two in a row
// mean the BIOS is refusing the write and the fans must be handed back.
constexpr int kMaxWriteFailures = 2;

class WmiEc final : public IEc {
public:
    ~WmiEc() override { stop(); }

    bool init(std::string* err) override {
        std::lock_guard lock(mu_);
        if (inited_)
            return true;

        std::string why;
        if (!wmi::open(&why)) {
            if (err)
                *err = why;
            return false;
        }
        for (int fan = 1; fan <= 2; fan++) {
            wmi::FanInfo info;
            if (!wmi::read_fan_info(fan, &info) || info.duty < 0) {
                if (err)
                    *err = "WMI 风扇接口无响应（BIOS 没有 WMBB 方法或方法号不匹配）";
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
        std::lock_guard lock(mu_);
        if (failed_)
            return -1;
        if (auto_mode_[0] || auto_mode_[1])
            return -1; // a partial auto hand-off cannot be safely mixed with 0x68
        int next[2] = {duty_[0], duty_[1]};
        next[fan - 1] = percent * 255 / 100;
        if (next[0] < 0 || next[1] < 0)
            return -1;
        const auto now = clock::now();
        if (!wmi::set_duty(next[0], next[1])) {
            note_write_failure("set duty");
            return -1;
        }
        write_failures_ = 0;
        duty_[0] = next[0];
        duty_[1] = next[1];
        expect_[0] = duty_[0];
        expect_[1] = duty_[1];
        manual_touched_[0] = true;
        manual_touched_[1] = true;
        read_failures_ = 0;
        if (!wrote_) {
            // First unverified write of a batch: arm the verification timer now
            // and never postpone it on subsequent writes.
            wrote_ = true;
            history_.clear();
            next_check_at_ = now + kVerifyInterval;
        }
        last_write_at_ = now;
        history_.push_back(DutySample{now, {duty_[0], duty_[1]}});
        while (history_.size() > 32)
            history_.pop_front();
        wake_cv_.notify_all();
        return 0;
    }

    int set_auto(int fan) override {
        if (fan != 1 && fan != 2)
            return -1;
        const auto deadline = clock::now() + kSetAutoBudget;
        std::unique_lock<std::timed_mutex> lock(mu_, std::defer_lock);
        if (!lock.try_lock_until(deadline)) {
            errorf("WMI set_auto(fan {}): backend lock not acquired within {} ms",
                   fan, kSetAutoBudget.count());
            return -1;
        }
        if (clock::now() >= deadline) {
            errorf("WMI set_auto(fan {}): budget exhausted before the write", fan);
            return -1;
        }
        const bool ok = wmi::set_auto(fan == 1 ? 0x1u : 0x2u);
        if (!ok) {
            wake_cv_.notify_all();
            return -1;
        }
        if (manual_touched_[fan - 1]) {
            // The BIOS returns the method id even when the write was skipped
            // (ECOK=0), so a successful call proves nothing. The fan was driven
            // with a manual duty before: auto mode is only confirmed when the
            // readback no longer matches that manual duty. This is a heuristic
            // (a fan curve that lands within kDutyTolerance of the last manual
            // duty looks the same), so an unconfirmed readback does NOT undo the
            // accepted hand-back: the caller gets kEcAutoUnconfirmed and can
            // still treat a user-requested pause as paused.
            const int manual_duty = duty_[fan - 1];
            bool confirmed = false;
            for (int attempt = 0; attempt < 5 && clock::now() < deadline; ++attempt) {
                wmi::FanInfo info;
                if (wmi::read_fan_info(fan, &info)) {
                    if (info.duty >= 0 && std::abs(info.duty - manual_duty) > kDutyTolerance) {
                        confirmed = true;
                        break;
                    }
                } else if (wmi::unresponsive()) {
                    break;
                }
                const auto remain = deadline - clock::now();
                if (attempt < 4 && remain > std::chrono::milliseconds(0)) {
                    const auto slice =
                        remain < std::chrono::steady_clock::duration(std::chrono::milliseconds(250))
                            ? remain
                            : std::chrono::steady_clock::duration(std::chrono::milliseconds(250));
                    std::this_thread::sleep_for(slice);
                }
            }
            manual_touched_[fan - 1] = false;
            auto_mode_[fan - 1] = true;
            duty_[fan - 1] = -1;
            wrote_ = false;
            history_.clear();
            write_failures_ = 0;
            read_failures_ = 0;
            strikes_ = 0;
            if (!confirmed) {
                wake_cv_.notify_all();
                if (wmi::unresponsive()) {
                    errorf("WMI set_auto(fan {}) accepted but the timeout latch prevented readback "
                           "confirmation", fan);
                    return -1;
                }
                errorf("WMI set_auto(fan {}) accepted; readback stayed within {} duty steps of the "
                       "manual duty {} within the {} ms budget; EC auto hand-back is unconfirmed",
                       fan, kDutyTolerance, manual_duty, kSetAutoBudget.count());
                return kEcAutoUnconfirmed;
            }
        }
        auto_mode_[fan - 1] = true;
        duty_[fan - 1] = -1;
        wrote_ = false;
        history_.clear();
        read_failures_ = 0;
        strikes_ = 0;
        write_failures_ = 0;
        wake_cv_.notify_all();
        return 0;
    }

    bool read_rpms(int* fan1_rpm, int* fan2_rpm) override {
        if (!fan1_rpm || !fan2_rpm)
            return false;
        *fan1_rpm = -1;
        *fan2_rpm = -1;
        std::uint8_t buf[256] = {};
        const bool ok = wmi::read_device(buf, sizeof(buf));
        if (!ok)
            return false;
        const auto rpm_from_count = [](int count) {
            return count <= 0 ? 0 : static_cast<int>(kRpmNumerator / count + 0.5);
        };
        const int count1 = (buf[2] << 8) | buf[3];
        const int count2 = (buf[4] << 8) | buf[5];
        *fan1_rpm = rpm_from_count(count1);
        *fan2_rpm = rpm_from_count(count2);
        return true;
    }

    const char* backend() const override { return "WMI"; }
    bool unresponsive() const override {
        return wmi::unresponsive() || failed_latched_.load(std::memory_order_acquire);
    }

private:
    struct DutySample {
        clock::time_point at;
        int duty[2];
    };

    void stop() {
        {
            std::lock_guard lock(mu_);
            running_ = false;
        }
        wake_cv_.notify_all();
        if (worker_.joinable())
            worker_.join();
        std::lock_guard lock(mu_);
        inited_ = false;
    }

    void latch_failed(const char* why) {
        failed_ = true;
        failed_latched_.store(true, std::memory_order_release);
        wrote_ = false;
        history_.clear();
        errorf("WMI fan backend latched failed ({}); restoring EC auto", why);
        wmi::set_auto(0x0F);
        wake_cv_.notify_all();
    }

    // A single write failure is retried by the control loop on its next tick;
    // only consecutive failures latch the backend and hand the fans back.
    void note_write_failure(const char* what) {
        ++write_failures_;
        if (write_failures_ < kMaxWriteFailures) {
            errorf("WMI fan write failed ({}), attempt {}/{}; will retry on the next control cycle",
                   what, write_failures_, kMaxWriteFailures);
            return;
        }
        write_failures_ = 0;
        latch_failed(what);
    }

    // The BIOS returns the method id even when it skipped the write (ECOK=0),
    // so a write is only trusted after a readback matches. Checks run at a fixed
    // cadence from the first unverified write (never postponed by newer writes)
    // and compare against the duty written at least kApplyDelay ago.
    void watchdog() {
        std::unique_lock<std::timed_mutex> lock(mu_);
        while (running_) {
            // No verification is needed until a write is pending. Waiting on
            // the condition variable also lets stop() join immediately.
            if (failed_ || !wrote_) {
                wake_cv_.wait(lock);
                continue;
            }
            const auto now = clock::now();
            if (now < next_check_at_) {
                wake_cv_.wait_until(lock, next_check_at_);
                continue;
            }
            const DutySample* target = nullptr;
            for (const auto& sample : history_) {
                if (sample.at <= now - kApplyDelay)
                    target = &sample;
                else
                    break;
            }
            if (!target) {
                next_check_at_ = now + std::chrono::milliseconds(100);
                continue;
            }
            const int want1 = target->duty[0];
            const int want2 = target->duty[1];
            wmi::FanInfo i1, i2;
            if (!wmi::read_fan_info(1, &i1) || !wmi::read_fan_info(2, &i2)) {
                if (++read_failures_ >= 2) {
                    read_failures_ = 0;
                    latch_failed("duty readback failed twice");
                } else {
                    next_check_at_ = clock::now() + kRetryDelay;
                }
                continue;
            }
            read_failures_ = 0;
            const bool ok1 = std::abs(i1.duty - want1) <= kDutyTolerance;
            const bool ok2 = std::abs(i2.duty - want2) <= kDutyTolerance;
            const auto checked_at = clock::now();
            if (ok1 && ok2) {
                strikes_ = 0;
                if (checked_at - last_write_at_ >= kApplyDelay) {
                    // No newer write is pending: every applied duty is verified.
                    wrote_ = false;
                    history_.clear();
                } else {
                    next_check_at_ = checked_at + kVerifyInterval;
                }
                continue;
            }
            if (++strikes_ < 2) {
                next_check_at_ = checked_at + kRetryDelay;
                continue;
            }
            strikes_ = 0;
            errorf("WMI duty readback mismatch (want {}/{}, got {}/{}); restoring EC auto",
                   want1, want2, i1.duty, i2.duty);
            latch_failed("duty readback mismatch");
        }
    }

    std::timed_mutex mu_;
    std::condition_variable_any wake_cv_;
    std::thread worker_;
    bool running_ = false;
    bool inited_ = false;
    bool failed_ = false;
    bool wrote_ = false;
    int strikes_ = 0;
    int read_failures_ = 0;
    int write_failures_ = 0;
    bool auto_mode_[2] = {false, false};
    // True once set_speed wrote a manual duty for the fan; set_auto only needs
    // a readback confirmation for fans that were actually taken over.
    bool manual_touched_[2] = {false, false};
    std::atomic<bool> failed_latched_{false};
    int duty_[2] = {-1, -1};
    int expect_[2] = {-1, -1};
    clock::time_point next_check_at_{};
    clock::time_point last_write_at_{};
    std::deque<DutySample> history_;
};

} // namespace

std::unique_ptr<IEc> make_wmi_ec() { return std::make_unique<WmiEc>(); }

} // namespace cfc