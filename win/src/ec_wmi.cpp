// Fan control through the BIOS WMI method interface (no third-party driver).
#include "ec.hpp"

#include "log.hpp"
#include "wmi_acpi.hpp"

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

// Tach counts from method 0x0C are periods: RPM ~= constant / count. The
// constant was checked against the EC's own RPM readout on NH5xJNX; it only
// affects the displayed number, never the control law.
constexpr double kRpmNumerator = 1500000.0;

// A write is considered applied when the readback is within this many duty
// steps; the EC rounds and refreshes lazily.
constexpr int kDutyTolerance = 8;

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
        if (!wmi::set_duty(next[0], next[1])) {
            note_failure("set duty");
            return -1;
        }
        duty_[0] = next[0];
        duty_[1] = next[1];
        expect_[0] = duty_[0];
        expect_[1] = duty_[1];
        manual_touched_[0] = true;
        manual_touched_[1] = true;
        wrote_ = true;
        read_failures_ = 0;
        // The BIOS/EC needs a moment to apply a new duty. Sleep until the first
        // meaningful readback instead of waking the old worker every 500 ms.
        next_check_at_ = clock::now() + std::chrono::milliseconds(1500);
        wake_cv_.notify_all();
        return 0;
    }

    int set_auto(int fan) override {
        if (fan != 1 && fan != 2)
            return -1;
        std::lock_guard lock(mu_);
        const bool ok = wmi::set_auto(fan == 1 ? 0x1u : 0x2u);
        if (!ok) {
            wake_cv_.notify_all();
            return -1;
        }
        if (manual_touched_[fan - 1]) {
            // The BIOS returns the method id even when the write was skipped
            // (ECOK=0), so a successful call proves nothing. The fan was driven
            // with a manual duty before: auto mode is only confirmed when the
            // readback no longer matches that manual duty. The EC applies mode
            // changes lazily, so poll briefly before giving up.
            bool confirmed = false;
            for (int attempt = 0; attempt < 5; ++attempt) {
                wmi::FanInfo info;
                if (wmi::read_fan_info(fan, &info)) {
                    if (info.duty >= 0 && std::abs(info.duty - duty_[fan - 1]) > kDutyTolerance) {
                        confirmed = true;
                        break;
                    }
                } else if (wmi::unresponsive()) {
                    break;
                }
                if (attempt < 4)
                    std::this_thread::sleep_for(std::chrono::milliseconds(250));
            }
            if (!confirmed) {
                if (wmi::unresponsive()) {
                    wake_cv_.notify_all();
                    return -1;
                }
                errorf("WMI set_auto(fan {}) accepted but readback still matches manual duty {}; "
                       "EC auto hand-back is unconfirmed",
                       fan, duty_[fan - 1]);
                wake_cv_.notify_all();
                return kEcAutoUnconfirmed;
            }
            manual_touched_[fan - 1] = false;
        }
        auto_mode_[fan - 1] = true;
        duty_[fan - 1] = -1;
        wrote_ = false;
        read_failures_ = 0;
        strikes_ = 0;
        wake_cv_.notify_all();
        return 0;
    }

    bool read_rpms(int* fan1_rpm, int* fan2_rpm) override {
        if (!fan1_rpm || !fan2_rpm)
            return false;
        *fan1_rpm = -1;
        *fan2_rpm = -1;
        std::uint8_t buf[256] = {};
        if (!wmi::read_device(buf, sizeof(buf)))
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

    void note_failure(const char* what) {
        failed_ = true;
        failed_latched_.store(true, std::memory_order_release);
        wrote_ = false;
        errorf("WMI fan write failed ({}); restoring EC auto", what);
        wmi::set_auto(0x0F);
        wake_cv_.notify_all();
    }

    // The BIOS returns the method id even when it skipped the write (ECOK=0),
    // so a write is only trusted after a readback matches.
    void watchdog() {
        std::unique_lock lock(mu_);
        while (running_) {
            // No verification is needed until a write is pending. Waiting on
            // the condition variable also lets stop() join immediately.
            if (failed_ || !wrote_) {
                wake_cv_.wait(lock);
                continue;
            }
            if (clock::now() < next_check_at_) {
                wake_cv_.wait_until(lock, next_check_at_);
                continue;
            }

            wmi::FanInfo i1, i2;
            if (!wmi::read_fan_info(1, &i1) || !wmi::read_fan_info(2, &i2)) {
                if (++read_failures_ >= 2) {
                    errorf("WMI duty readback failed twice; restoring EC auto");
                    wmi::set_auto(0x0F);
                    failed_ = true;
                    failed_latched_.store(true, std::memory_order_release);
                    wrote_ = false;
                } else {
                    next_check_at_ = clock::now() + std::chrono::milliseconds(500);
                }
                continue;
            }
            read_failures_ = 0;
            const bool ok1 = std::abs(i1.duty - expect_[0]) <= kDutyTolerance;
            const bool ok2 = std::abs(i2.duty - expect_[1]) <= kDutyTolerance;
            if (ok1 && ok2) {
                strikes_ = 0;
                wrote_ = false;
                continue;
            }
            if (++strikes_ < 2) {
                next_check_at_ = clock::now() + std::chrono::milliseconds(500);
                continue;
            }
            errorf("WMI duty readback mismatch (want {}/{}, got {}/{}); restoring EC auto",
                   expect_[0], expect_[1], i1.duty, i2.duty);
            wmi::set_auto(0x0F);
            failed_ = true;
            failed_latched_.store(true, std::memory_order_release);
            wrote_ = false;
        }
    }

    std::mutex mu_;
    std::condition_variable_any wake_cv_;
    std::thread worker_;
    bool running_ = false;
    bool inited_ = false;
    bool failed_ = false;
    bool wrote_ = false;
    int strikes_ = 0;
    int read_failures_ = 0;
    bool auto_mode_[2] = {false, false};
    // True once set_speed wrote a manual duty for the fan; set_auto only needs
    // a readback confirmation for fans that were actually taken over.
    bool manual_touched_[2] = {false, false};
    std::atomic<bool> failed_latched_{false};
    int duty_[2] = {-1, -1};
    int expect_[2] = {-1, -1};
    clock::time_point next_check_at_{};
};

} // namespace

std::unique_ptr<IEc> make_wmi_ec() { return std::make_unique<WmiEc>(); }

} // namespace cfc
