#include "sensors_timeout.hpp"

#include "log.hpp"
#include "timed_executor.hpp"

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace cfc {

using RunResult = TimedExecutor::RunResult;

namespace {

// Process-lifetime latch: set only when the CPU temperature channel itself
// timed out (open/cpu_temp_c) with process_lifetime_latch enabled. Auxiliary
// channels (energy display, GPU meter, GPU clients) and their timeouts never
// touch this latch. make_real_sensors() opts out so the user's Reload button
// can always attempt a fresh connection.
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
    // Detection never ran, so presence is unknown rather than "no GPU".
    GpuPresence gpu_presence() const override { return GpuPresence::Unknown; }
    QueryStatus gpu_meter(GpuMeter*) override { return QueryStatus::Timeout; }
    QueryStatus gpu_clients(const std::vector<std::string>&, GpuProcList*) override {
        return QueryStatus::Timeout;
    }
    bool unresponsive() const override { return true; }
};

// Fault domains are split across independent single-worker executors so a hung
// optional call can never occupy the queue ahead of the core temperature read:
//   core_    : open, cpu_temp_c (the safety-critical temperature channel)
//   energy_  : cpu_energy_uj + open metadata (display-only power)
//   gpu_     : detect_gpu, gpu_meter
//   clients_ : gpu_clients (process list)
// unresponsive() reflects ONLY the core temperature channel: a dead GPU query
// or dead energy counter degrades that feature (returns Timeout/nullopt, fails
// fast afterwards) while CPU temperature control keeps running.
class TimedSensors final : public ISensors {
public:
    TimedSensors(std::shared_ptr<ISensors> inner, std::chrono::milliseconds timeout,
                 bool process_lifetime_latch)
        : inner_(std::move(inner)),
          timeout_(timeout),
          process_lifetime_latch_(process_lifetime_latch),
          process_latch_(process_lifetime_latch &&
                         g_sensor_backend_poisoned.load(std::memory_order_acquire)) {
        if (!process_latch_) {
            core_ = std::make_unique<TimedExecutor>(timeout_, "sensor core executor");
            energy_ = std::make_unique<TimedExecutor>(timeout_, "sensor energy executor");
            gpu_ = std::make_unique<TimedExecutor>(timeout_, "sensor gpu executor");
            clients_ = std::make_unique<TimedExecutor>(timeout_, "sensor gpu-clients executor");
        }
    }

    bool open(std::string* err) override {
        if (process_latch_) {
            if (err)
                *err = "传感器后端此前已超时锁定；请重启进程后再试";
            return false;
        }
        if (!core_)
            return false;

        struct OpenResult {
            bool ok = false;
            std::string error;
        };
        auto result = std::make_shared<OpenResult>();
        // Every task owns a shared_ptr copy of the backend. A task that outlives
        // a timed-out executor (and even this wrapper) therefore keeps the
        // backend, including GpuSensors/NVML, alive until the call returns.
        const std::shared_ptr<ISensors> inner = inner_;
        const auto open_status =
            core_->run_result([inner, result] { result->ok = inner->open(&result->error); });
        if (open_status != RunResult::Ok) {
            if (err) {
                if (open_status == RunResult::Timeout)
                    *err = "传感器初始化超时；底层驱动调用可能卡死";
                else if (open_status == RunResult::TaskException)
                    *err = "传感器初始化内部异常";
                else
                    *err = "传感器初始化被中止";
            }
            if (open_status == RunResult::Timeout)
                latch_process();
            return false;
        }
        if (!result->ok) {
            if (err)
                *err = result->error;
            return false;
        }

        // Open metadata (source name + raw debug dump) gets its own bounded
        // run on the auxiliary executor. cpu_temp_debug() scans all cores on
        // the real backend, and folding it into the open budget could push a
        // slow-but-successful open past the deadline. A timeout here degrades
        // only the aux channel (empty metadata); open still succeeds.
        struct MetaResult {
            std::string source;
            std::string debug;
        };
        auto meta = std::make_shared<MetaResult>();
        const std::shared_ptr<ISensors> meta_inner = inner_;
        if (energy_->run_result([meta_inner, meta] {
                meta->source = meta_inner->temp_source_name();
                meta->debug = meta_inner->cpu_temp_debug();
            }) == RunResult::Ok) {
            source_ = std::move(meta->source);
            debug_ = std::move(meta->debug);
        }

        // GPU detection is optional and may load NVML or spawn nvidia-smi; it
        // runs on the GPU executor with its own budget so a slow/hung GPU
        // driver can never fail or poison the CPU sensor open.
        struct GpuResult {
            GpuPresence presence = GpuPresence::Unknown;
        };
        auto gpu = std::make_shared<GpuResult>();
        const std::shared_ptr<ISensors> gpu_inner = inner_;
        const auto gpu_status = gpu_->run_result([gpu_inner, gpu] {
            gpu_inner->detect_gpu();
            gpu->presence = gpu_inner->gpu_presence();
        });
        // A timeout/exception/failed worker leaves the state Unknown: never
        // assume "no dGPU" just because detection did not finish.
        if (gpu_status == RunResult::Ok) {
            gpu_presence_.store(gpu->presence, std::memory_order_release);
            if (gpu->presence == GpuPresence::Unknown)
                log("GPU detection was inconclusive; GPU state is unknown");
        } else {
            gpu_presence_.store(GpuPresence::Unknown, std::memory_order_release);
            if (gpu_status == RunResult::Timeout)
                log("GPU detection timed out; GPU state is unknown");
        }

        return true;
    }

    std::optional<int> cpu_temp_c() override {
        if (core_dead())
            return std::nullopt;
        struct Result {
            std::optional<int> value;
        };
        auto result = std::make_shared<Result>();
        const std::shared_ptr<ISensors> inner = inner_;
        const auto status =
            core_->run_result([inner, result] { result->value = inner->cpu_temp_c(); });
        if (status == RunResult::Timeout) {
            latch_process();
            return std::nullopt;
        }
        if (status != RunResult::Ok)
            return std::nullopt; // task exception: ordinary failed sample, worker stays healthy
        return result->value;
    }

    std::optional<std::uint64_t> cpu_energy_uj() override {
        if (core_dead() || !energy_ || energy_->unresponsive())
            return std::nullopt;
        struct Result {
            std::optional<std::uint64_t> value;
        };
        auto result = std::make_shared<Result>();
        const std::shared_ptr<ISensors> inner = inner_;
        const auto status = energy_->run_result(
            [inner, result] { result->value = inner->cpu_energy_uj(); });
        if (status == RunResult::Timeout) {
            // Display-only power: never latch the process or mark the core
            // temperature channel unresponsive. Future calls fail fast.
            errorf("sensor energy executor timed out after {} ms; CPU power display disabled",
                   timeout_.count());
            return std::nullopt;
        }
        if (status != RunResult::Ok)
            return std::nullopt;
        return result->value;
    }

    GpuPresence gpu_presence() const override {
        return gpu_presence_.load(std::memory_order_acquire);
    }

    QueryStatus gpu_meter(GpuMeter* out) override {
        if (!out)
            return QueryStatus::Failed;
        // If the core temperature channel is already dead the whole sensor
        // backend is being torn down; fail fast like before.
        if (core_dead())
            return QueryStatus::Timeout;
        if (!gpu_ || gpu_->unresponsive())
            return QueryStatus::Timeout;
        struct Result {
            QueryStatus status = QueryStatus::Failed;
            GpuMeter meter;
        };
        auto result = std::make_shared<Result>();
        const std::shared_ptr<ISensors> inner = inner_;
        const auto run = gpu_->run_result(
            [inner, result] { result->status = inner->gpu_meter(&result->meter); });
        if (run == RunResult::Timeout)
            return QueryStatus::Timeout; // worker may still write result; do not read it
        if (run != RunResult::Ok)
            return QueryStatus::Failed; // task exception: not a timeout, GPU executor stays usable
        if (result->status == QueryStatus::Ok)
            *out = result->meter;
        return result->status;
    }

    QueryStatus gpu_clients(const std::vector<std::string>& exclude, GpuProcList* out) override {
        if (!out)
            return QueryStatus::Failed;
        if (core_dead())
            return QueryStatus::Timeout;
        if (!clients_ || clients_->unresponsive())
            return QueryStatus::Timeout;
        struct Result {
            QueryStatus status = QueryStatus::Failed;
            GpuProcList procs;
        };
        auto result = std::make_shared<Result>();
        const std::shared_ptr<ISensors> inner = inner_;
        const auto run = clients_->run_result(
            [inner, result, exclude] { result->status = inner->gpu_clients(exclude, &result->procs); });
        if (run == RunResult::Timeout)
            return QueryStatus::Timeout;
        if (run != RunResult::Ok)
            return QueryStatus::Failed;
        if (result->status == QueryStatus::Ok)
            *out = std::move(result->procs);
        return result->status;
    }

    std::string cpu_temp_debug() const override { return debug_; }

    std::string temp_source_name() const override { return source_; }

    // Only the core temperature channel defines "sensors unresponsive": this is
    // what Control checks to halt software fan control. Optional channels have
    // their own fail-fast state and must not trip this.
    bool unresponsive() const override {
        if (process_latch_)
            return true;
        return core_ && core_->unresponsive();
    }

private:
    bool core_dead() const { return !core_ || core_->unresponsive(); }

    void latch_process() {
        if (process_lifetime_latch_ && !g_sensor_backend_poisoned.exchange(true, std::memory_order_acq_rel))
            errorf("core CPU temperature channel timed out; process-lifetime sensor latch set");
    }

    // Shared with in-flight tasks: an executor worker that timed out may still
    // be blocked inside the backend, so the backend must outlive the wrapper.
    std::shared_ptr<ISensors> inner_;
    std::chrono::milliseconds timeout_;
    bool process_lifetime_latch_ = true;
    bool process_latch_ = false;
    std::unique_ptr<TimedExecutor> core_;
    std::unique_ptr<TimedExecutor> energy_;
    std::unique_ptr<TimedExecutor> gpu_;
    std::unique_ptr<TimedExecutor> clients_;
    std::string source_;
    std::string debug_;
    std::atomic<GpuPresence> gpu_presence_{GpuPresence::Unknown};
};

} // namespace

std::unique_ptr<ISensors> make_timed_sensors(std::unique_ptr<ISensors> inner,
                                             std::chrono::milliseconds timeout,
                                             bool process_lifetime_latch) {
    if (process_lifetime_latch &&
        g_sensor_backend_poisoned.load(std::memory_order_acquire))
        return std::make_unique<UnavailableSensors>();
    std::shared_ptr<ISensors> shared_inner(std::move(inner));
    return std::make_unique<TimedSensors>(std::move(shared_inner), timeout, process_lifetime_latch);
}

void reset_sensor_timeout_latch_for_testing() {
    g_sensor_backend_poisoned.store(false, std::memory_order_release);
}

} // namespace cfc