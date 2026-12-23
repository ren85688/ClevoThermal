#include "sensors_timeout.hpp"

#include "timed_executor.hpp"

#include <atomic>
#include <string>
#include <utility>

namespace cfc {
namespace {

class TimedSensors final : public ISensors {
public:
    TimedSensors(std::unique_ptr<ISensors> inner, std::chrono::milliseconds timeout)
        : inner_(std::move(inner)), executor_(timeout, "sensor driver call") {}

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
        if (!executor_.run([inner, result] { result->value = inner->cpu_temp_c(); }))
            return std::nullopt;
        return result->value;
    }

    std::optional<std::uint64_t> cpu_energy_uj() override {
        struct Result {
            std::optional<std::uint64_t> value;
        };
        auto result = std::make_shared<Result>();
        const auto inner = inner_;
        if (!executor_.run([inner, result] { result->value = inner->cpu_energy_uj(); }))
            return std::nullopt;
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
            }))
            return QueryStatus::Timeout;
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
            }))
            return QueryStatus::Timeout;
        if (result->status == QueryStatus::Ok && out)
            *out = std::move(result->list);
        return result->status;
    }

    std::string cpu_temp_debug() const override { return debug_; }
    std::string temp_source_name() const override { return temp_source_; }
    bool unresponsive() const override { return executor_.unresponsive(); }

private:
    std::shared_ptr<ISensors> inner_;
    TimedExecutor executor_;
    std::atomic<bool> gpu_present_{false};
    std::string temp_source_;
    std::string debug_;
};

} // namespace

std::unique_ptr<ISensors> make_timed_sensors(std::unique_ptr<ISensors> inner,
                                             std::chrono::milliseconds timeout) {
    return std::make_unique<TimedSensors>(std::move(inner), timeout);
}

} // namespace cfc
