// Fan control through the BIOS WMI method interface (no third-party driver).
#include "ec.hpp"

#include "log.hpp"
#include "wmi_acpi.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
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

        duty_[fan - 1] = percent * 255 / 100;
        if (!wmi::set_duty(duty_[0], duty_[1])) {
            note_failure("set duty");
            return -1;
        }
        expect_[0] = duty_[0];
        expect_[1] = duty_[1];
        wrote_ = true;
        write_at_ = clock::now();
        return 0;
    }

    int set_auto(int fan) override {
        if (fan != 1 && fan != 2)
            return -1;
        std::lock_guard lock(mu_);
        wrote_ = false;
        duty_[fan - 1] = -1;
        return wmi::set_auto(fan == 1 ? 0x1u : 0x2u) ? 0 : -1;
    }

    int rpm(int fan) override {
        if (fan != 1 && fan != 2)
            return -1;
        std::uint8_t buf[256] = {};
        if (!wmi::read_device(buf, sizeof(buf)))
            return -1;
        const int off = fan == 1 ? 2 : 4;
        const int count = (buf[off] << 8) | buf[off + 1];
        if (count <= 0)
            return 0;
        return static_cast<int>(kRpmNumerator / count + 0.5);
    }

    const char* backend() const override { return "WMI"; }

private:
    void stop() {
        {
            std::lock_guard lock(mu_);
            running_ = false;
        }
        if (worker_.joinable())
            worker_.join();
        std::lock_guard lock(mu_);
        inited_ = false;
    }

    void note_failure(const char* what) {
        failed_ = true;
        wrote_ = false;
        errorf("WMI fan write failed ({}); restoring EC auto", what);
        wmi::set_auto(0x0F);
    }

    // The BIOS returns the method id even when it skipped the write (ECOK=0),
    // so a write is only trusted after a readback matches.
    void watchdog() {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            std::lock_guard lock(mu_);
            if (!running_)
                return;
            if (failed_ || !wrote_)
                continue;
            if (clock::now() - write_at_ < std::chrono::milliseconds(1500))
                continue;

            wmi::FanInfo i1, i2;
            if (!wmi::read_fan_info(1, &i1) || !wmi::read_fan_info(2, &i2))
                continue;
            const bool ok1 = std::abs(i1.duty - expect_[0]) <= kDutyTolerance;
            const bool ok2 = std::abs(i2.duty - expect_[1]) <= kDutyTolerance;
            if (ok1 && ok2) {
                strikes_ = 0;
                wrote_ = false;
                continue;
            }
            if (++strikes_ < 2)
                continue;
            errorf("WMI duty readback mismatch (want {}/{}, got {}/{}); restoring EC auto",
                   expect_[0], expect_[1], i1.duty, i2.duty);
            wmi::set_auto(0x0F);
            failed_ = true;
            wrote_ = false;
        }
    }

    std::mutex mu_;
    std::thread worker_;
    std::atomic<bool> running_{false};
    bool inited_ = false;
    bool failed_ = false;
    bool wrote_ = false;
    int strikes_ = 0;
    int duty_[2] = {-1, -1};
    int expect_[2] = {-1, -1};
    clock::time_point write_at_{};
};

} // namespace

std::unique_ptr<IEc> make_wmi_ec() { return std::make_unique<WmiEc>(); }

} // namespace cfc
