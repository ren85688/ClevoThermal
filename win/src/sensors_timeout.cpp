#include "sensors_timeout.hpp"

#include "timed_executor.hpp"

#include <atomic>
#include <string>
#include <utility>

namespace cfc {
namespace {
std::atomic<bool> g_sensor_backend_poisoned{false};

class UnavailableSensors final : public ISensors {
public:
    bool open(std::string* err) override {
        if (err)
            *err = "传感器后端此前已超时锁定；请重启进程后再试";
        return false;
    }
    std::optional<int> cpu_temp_c() override { return std::nullopt; }
    std::optional<std::uint64_t> cpu_energy_uj() override { return std::nullopt; }
    bool gpu_present() const override { return false; }
    QueryStatus gpu_meter(GpuMeter*) override { return QueryStatus::Timeout; }
    QueryStatus gpu_clients(const std::vector<std::string>&, GpuProcList*) override {
        return QueryStatus::Timeout;
    }
    bool unresponsive() const override { return true; }
};

class TimedSensors final : public ISensors {
public:
    TimedSensors(std::unique_ptr<ISensors> inner, std::chrono::milliseconds timeout,
                 bool process_lifetime_latch)
        : inner_(std::move(inner)), executor_(timeout, "sensor driver call"),
          process_lifetime_latch_(process_lifetime_latch) {}

    bool open(std::string* err) override {
        struct Result {
            bool ok = false;
            std::string error;
            bool gpu = false;
            std::string source;
            std::string debug;
        };
        auto result = std::make_shared<Result>();
        const auto inner = inner_;
        if (!executor_.run([inner, result] {
                result->ok = inner->open(&result->error);
                if (result->ok) {
                    result->gpu = inner->gpu_present();
                    result->source = inner->temp_source_name();
                    result->debug = inner->cpu_temp_debug();
                }
            })) {
            if (err)
                *err = "传感器初始化超时；底层驱动调用可能卡死";
            latch_process();
            return false;
        }
        if (!result->ok) {
            if (err)
                *err = result->error;
            return false;
        }
        gpu_present_.store(result->gpu, std::memory_order_release);
        temp_source_ = result->source;
        debug_ = result->debug;
        return true;
    }

    std::optional<int> cpu_temp_c() override {
        struct Result {
            std::optional<int> value;
        };
        auto result = std::make_shared<Result>();
        const auto inner = inner_;
        if (!executor_.run([inner, result] { result->value = inner->cpu_temp_c(); })) {
            latch_process();
            return std::nullopt;
        }
        return result->value;
    }

    std::optional<std::uint64_t> cpu_energy_uj() override {
        struct Result {
            std::optional<std::uint64_t> value;
        };
        auto result = std::make_shared<Result>();
        const auto inner = inner_;
        if (!executor_.run([inner, result] { result->value = inner->cpu_energy_uj(); })) {
            latch_process();
            return std::nullopt;
        }
        return result->value;
    }

    bool gpu_present() const override {
        return gpu_present_.load(std::memory_order_acquire);
    }

    QueryStatus gpu_meter(GpuMeter* out) override {
        struct Result {
            QueryStatus status = QueryStatus::Failed;
            GpuMeter meter;
        };
        auto result = std::make_shared<Result>();
        const auto inner = inner_;
        if (!executor_.run([inner, result] {
                result->status = inner->gpu_meter(&result->meter);
            })) {
            latch_process();
            return QueryStatus::Timeout;
        }
        if (result->status == QueryStatus::Ok && out)
            *out = result->meter;
        return result->status;
    }

    QueryStatus gpu_clients(const std::vector<std::string>& exclude,
                            GpuProcList* out) override {
        struct Result {
            QueryStatus status = QueryStatus::Failed;
            GpuProcList list;
        };
        auto result = std::make_shared<Result>();
        const auto inner = inner_;
        if (!executor_.run([inner, result, exclude] {
                result->status = inner->gpu_clients(exclude, &result->list);
            })) {
            latch_process();
            return QueryStatus::Timeout;
        }
        if (result->status == QueryStatus::Ok && out)
            *out = std::move(result->list);
        return result->status;
    }

    std::string cpu_temp_debug() const override { return debug_; }
    std::string temp_source_name() const override { return temp_source_; }
    bool unresponsive() const override { return executor_.unresponsive(); }

private:
    void latch_process() {
        if (process_lifetime_latch_ && executor_.unresponsive())
            g_sensor_backend_poisoned.store(true, std::memory_order_release);
    }
    std::shared_ptr<ISensors> inner_;
    TimedExecutor executor_;
    bool process_lifetime_latch_ = true;
    std::atomic<bool> gpu_present_{false};
    std::string temp_source_;
    std::string debug_;
};

} // namespace

std::unique_ptr<ISensors> make_timed_sensors(std::unique_ptr<ISensors> inner,
                                             std::chrono::milliseconds timeout,
                                             bool process_lifetime_latch) {
    if (process_lifetime_latch &&
        g_sensor_backend_poisoned.load(std::memory_order_acquire))
        return std::make_unique<UnavailableSensors>();
    return std::make_unique<TimedSensors>(std::move(inner), timeout, process_lifetime_latch);
}

void reset_sensor_timeout_latch_for_testing() {
    g_sensor_backend_poisoned.store(false, std::memory_order_release);
}

} // namespace cfc
